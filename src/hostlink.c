#include <errno.h>
#include <string.h>

#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <zmk/ble.h>
#include <zmk/battery.h>
#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/ble_active_profile_changed.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/endpoint_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/keymap.h>
#if IS_ENABLED(CONFIG_ZMK_USB)
#include <zmk/events/usb_conn_state_changed.h>
#include <zmk/usb.h>
#endif

LOG_MODULE_REGISTER(zmk_hostlink, CONFIG_ZMK_LOG_LEVEL);

#define HOSTLINK_UUID_SERVICE BT_UUID_128_ENCODE(0x87150000, 0xe023, 0x4257, 0xa933, 0xbd35e7b3ca74)
#define HOSTLINK_UUID_STATE   BT_UUID_128_ENCODE(0x87150001, 0xe023, 0x4257, 0xa933, 0xbd35e7b3ca74)
#define HOSTLINK_UUID_COMMAND BT_UUID_128_ENCODE(0x87150002, 0xe023, 0x4257, 0xa933, 0xbd35e7b3ca74)

#define HOSTLINK_STATE_VERSION 2
#define HOSTLINK_STATE_LEN 13
#define HOSTLINK_COMMAND_LEN 2
#define HOSTLINK_BATTERY_UNKNOWN 255
#define HOSTLINK_PROFILE_UNKNOWN 255
#define HOSTLINK_COMMAND_QUEUE_DEPTH 4

/* Output flags (state byte 12). The selected transport is in bits 0-1. */
#define HOSTLINK_OUT_TRANSPORT_USB 1
#define HOSTLINK_OUT_TRANSPORT_BLE 2
#define HOSTLINK_OUT_USB_POWERED BIT(2)
#define HOSTLINK_OUT_USB_HID_READY BIT(3)

/* Index of the state value in hostlink_svc.attrs: service, state declaration, state value. */
#define HOSTLINK_ATTR_STATE_VALUE 2

BUILD_ASSERT(ZMK_KEYMAP_LAYERS_LEN <= 32, "The layer mask in the state value holds IDs 0..31");
BUILD_ASSERT(ZMK_BLE_PROFILE_COUNT <= 8, "The profile masks in the state value hold profiles 0..7");

enum hostlink_op {
    HOSTLINK_OP_ACTIVATE = 1,
    HOSTLINK_OP_DEACTIVATE = 2,
    HOSTLINK_OP_TO_LAYER = 3,
};

struct hostlink_command {
    uint8_t op;
    uint8_t layer_id;
};

static atomic_t hostlink_notify_enabled;
static atomic_t hostlink_peripheral_battery = ATOMIC_INIT(HOSTLINK_BATTERY_UNKNOWN);

/* Only the state work handler reads or writes the fields below. */
static bool last_subscribed;
static bool last_notified_valid;
static uint8_t last_notified[HOSTLINK_STATE_LEN];

static void hostlink_state_work_handler(struct k_work *work);
static void hostlink_command_work_handler(struct k_work *work);

static K_WORK_DEFINE(hostlink_state_work, hostlink_state_work_handler);
static K_WORK_DEFINE(hostlink_command_work, hostlink_command_work_handler);
K_MSGQ_DEFINE(hostlink_command_msgq, sizeof(struct hostlink_command), HOSTLINK_COMMAND_QUEUE_DEPTH,
              1);

static uint8_t hostlink_output_flags(void) {
    uint8_t flags = 0;

    switch (zmk_endpoint_get_selected().transport) {
    case ZMK_TRANSPORT_USB:
        flags |= HOSTLINK_OUT_TRANSPORT_USB;
        break;
    case ZMK_TRANSPORT_BLE:
        flags |= HOSTLINK_OUT_TRANSPORT_BLE;
        break;
    default:
        break;
    }

#if IS_ENABLED(CONFIG_ZMK_USB)
    if (zmk_usb_is_powered()) {
        flags |= HOSTLINK_OUT_USB_POWERED;
    }
    if (zmk_usb_is_hid_ready()) {
        flags |= HOSTLINK_OUT_USB_HID_READY;
    }
#endif

    return flags;
}

static void hostlink_build_state(uint8_t out[HOSTLINK_STATE_LEN]) {
    uint32_t active_mask = 0;
    uint8_t paired_mask = 0;
    uint8_t connected_mask = 0;
    int active_profile = zmk_ble_active_profile_index();

    for (uint8_t id = 0; id < ZMK_KEYMAP_LAYERS_LEN; id++) {
        if (zmk_keymap_layer_active(id)) {
            active_mask |= BIT(id);
        }
    }

    for (uint8_t profile = 0; profile < ZMK_BLE_PROFILE_COUNT; profile++) {
        if (!zmk_ble_profile_is_open(profile)) {
            paired_mask |= BIT(profile);
        }
        if (zmk_ble_profile_is_connected(profile)) {
            connected_mask |= BIT(profile);
        }
    }

    out[0] = HOSTLINK_STATE_VERSION;
    out[1] = zmk_keymap_highest_layer_active();
    sys_put_le32(active_mask, &out[2]);
    out[6] = zmk_battery_state_of_charge();
    out[7] = (uint8_t)atomic_get(&hostlink_peripheral_battery);
    out[8] = (active_profile >= 0 && active_profile < ZMK_BLE_PROFILE_COUNT)
                 ? (uint8_t)active_profile
                 : HOSTLINK_PROFILE_UNKNOWN;
    out[9] = ZMK_BLE_PROFILE_COUNT;
    out[10] = paired_mask;
    out[11] = connected_mask;
    out[12] = hostlink_output_flags();
}

static ssize_t hostlink_read_state(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
                                   uint16_t len, uint16_t offset) {
    uint8_t value[HOSTLINK_STATE_LEN];

    hostlink_build_state(value);
    return bt_gatt_attr_read(conn, attr, buf, len, offset, value, sizeof(value));
}

static void hostlink_state_ccc_changed(const struct bt_gatt_attr *attr, uint16_t value) {
    atomic_set(&hostlink_notify_enabled, (value & BT_GATT_CCC_NOTIFY) ? 1 : 0);
    k_work_submit(&hostlink_state_work);
}

static ssize_t hostlink_write_command(struct bt_conn *conn, const struct bt_gatt_attr *attr,
                                      const void *buf, uint16_t len, uint16_t offset,
                                      uint8_t flags) {
    const uint8_t *data = buf;
    struct hostlink_command cmd;

    if (offset != 0) {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
    }
    if (len != HOSTLINK_COMMAND_LEN) {
        return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
    }

    cmd.op = data[0];
    cmd.layer_id = data[1];

    if (cmd.op < HOSTLINK_OP_ACTIVATE || cmd.op > HOSTLINK_OP_TO_LAYER ||
        cmd.layer_id >= ZMK_KEYMAP_LAYERS_LEN) {
        return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
    }

    /* A prepared write only validates the value. The command runs once, on the real write. */
    if (flags & BT_GATT_WRITE_FLAG_PREPARE) {
        return len;
    }

    if (k_msgq_put(&hostlink_command_msgq, &cmd, K_NO_WAIT) != 0) {
        return BT_GATT_ERR(BT_ATT_ERR_PREPARE_QUEUE_FULL);
    }

    k_work_submit(&hostlink_command_work);
    return len;
}

BT_GATT_SERVICE_DEFINE(
    hostlink_svc, BT_GATT_PRIMARY_SERVICE(BT_UUID_DECLARE_128(HOSTLINK_UUID_SERVICE)),
    BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(HOSTLINK_UUID_STATE),
                           BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY, BT_GATT_PERM_READ_ENCRYPT,
                           hostlink_read_state, NULL, NULL),
    BT_GATT_CCC(hostlink_state_ccc_changed,
                BT_GATT_PERM_READ_ENCRYPT | BT_GATT_PERM_WRITE_ENCRYPT),
    BT_GATT_CHARACTERISTIC(BT_UUID_DECLARE_128(HOSTLINK_UUID_COMMAND), BT_GATT_CHRC_WRITE,
                           BT_GATT_PERM_WRITE_ENCRYPT, NULL, hostlink_write_command, NULL));

static void hostlink_state_work_handler(struct k_work *work) {
    uint8_t value[HOSTLINK_STATE_LEN];
    bool subscribed = atomic_get(&hostlink_notify_enabled) != 0;
    int rc;

    if (subscribed != last_subscribed) {
        /* A new subscriber gets the current state, even when it did not change. */
        last_subscribed = subscribed;
        last_notified_valid = false;
    }

    if (!subscribed) {
        return;
    }

    hostlink_build_state(value);
    if (last_notified_valid && memcmp(value, last_notified, sizeof(value)) == 0) {
        return;
    }

    rc = bt_gatt_notify(NULL, &hostlink_svc.attrs[HOSTLINK_ATTR_STATE_VALUE], value,
                        sizeof(value));
    if (rc != 0) {
        LOG_DBG("State notify failed: %d", rc);
        last_notified_valid = false;
        return;
    }

    memcpy(last_notified, value, sizeof(value));
    last_notified_valid = true;
}

static void hostlink_command_work_handler(struct k_work *work) {
    struct hostlink_command cmd;

    while (k_msgq_get(&hostlink_command_msgq, &cmd, K_NO_WAIT) == 0) {
        int rc;

        switch (cmd.op) {
        case HOSTLINK_OP_ACTIVATE:
            rc = zmk_keymap_layer_activate(cmd.layer_id, true);
            break;
        case HOSTLINK_OP_DEACTIVATE:
            rc = zmk_keymap_layer_deactivate(cmd.layer_id, true);
            break;
        case HOSTLINK_OP_TO_LAYER:
            rc = zmk_keymap_layer_to(cmd.layer_id, true);
            break;
        default:
            rc = -EINVAL;
            break;
        }

        if (rc < 0) {
            LOG_WRN("Layer command %u on layer %u failed: %d", cmd.op, cmd.layer_id, rc);
        }
    }
}

/*
 * A host link (keyboard in the peripheral role) connects or disconnects. ZMK raises no event
 * for a profile that is not active. Split links use the central role and are skipped.
 */
static void hostlink_conn_changed(struct bt_conn *conn) {
    struct bt_conn_info info;

    if (bt_conn_get_info(conn, &info) == 0 && info.role == BT_CONN_ROLE_PERIPHERAL) {
        k_work_submit(&hostlink_state_work);
    }
}

static void hostlink_conn_connected(struct bt_conn *conn, uint8_t err) {
    ARG_UNUSED(err);
    hostlink_conn_changed(conn);
}

static void hostlink_conn_disconnected(struct bt_conn *conn, uint8_t reason) {
    ARG_UNUSED(reason);
    hostlink_conn_changed(conn);
}

BT_CONN_CB_DEFINE(hostlink_conn_cb) = {
    .connected = hostlink_conn_connected,
    .disconnected = hostlink_conn_disconnected,
};

static int hostlink_event_cb(const zmk_event_t *eh) {
    if (as_zmk_layer_state_changed(eh) != NULL || as_zmk_battery_state_changed(eh) != NULL ||
        as_zmk_ble_active_profile_changed(eh) != NULL || as_zmk_endpoint_changed(eh) != NULL) {
        k_work_submit(&hostlink_state_work);
    }

#if IS_ENABLED(CONFIG_ZMK_USB)
    if (as_zmk_usb_conn_state_changed(eh) != NULL) {
        k_work_submit(&hostlink_state_work);
    }
#endif

#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
    const struct zmk_peripheral_battery_state_changed *peripheral =
        as_zmk_peripheral_battery_state_changed(eh);

    /* Source 0 is the first peripheral (the right half). A level of 0 means it disconnected. */
    if (peripheral != NULL && peripheral->source == 0) {
        atomic_set(&hostlink_peripheral_battery, peripheral->state_of_charge == 0
                                                     ? HOSTLINK_BATTERY_UNKNOWN
                                                     : peripheral->state_of_charge);
        k_work_submit(&hostlink_state_work);
    }
#endif

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(hostlink, hostlink_event_cb);
ZMK_SUBSCRIPTION(hostlink, zmk_layer_state_changed);
ZMK_SUBSCRIPTION(hostlink, zmk_battery_state_changed);
ZMK_SUBSCRIPTION(hostlink, zmk_ble_active_profile_changed);
ZMK_SUBSCRIPTION(hostlink, zmk_endpoint_changed);
#if IS_ENABLED(CONFIG_ZMK_USB)
ZMK_SUBSCRIPTION(hostlink, zmk_usb_conn_state_changed);
#endif
#if IS_ENABLED(CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING)
ZMK_SUBSCRIPTION(hostlink, zmk_peripheral_battery_state_changed);
#endif
