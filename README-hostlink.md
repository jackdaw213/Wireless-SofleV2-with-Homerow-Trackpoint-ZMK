# Host link (hostlink)

hostlink is a ZMK module. It adds a BLE GATT service to the central half. A host can:

- read the layer state, the battery levels, the BLE profiles, and the output state,
- receive a notification when the state changes,
- send layer commands.

## Enable

In `config/sofle.conf`:

```
CONFIG_ZMK_SPLIT_BLE_CENTRAL_BATTERY_LEVEL_FETCHING=y
CONFIG_ZMK_HOSTLINK=y
```

`CONFIG_ZMK_HOSTLINK` needs `CONFIG_ZMK_BLE`. On a split keyboard, it needs the central role (`CONFIG_ZMK_SPLIT_ROLE_CENTRAL`). The peripheral half ignores the line and Kconfig prints a warning.

## GATT service

Service UUID: `87150000-e023-4257-a933-bd35e7b3ca74`

| Characteristic | UUID | Properties | Permissions |
|---|---|---|---|
| STATE | `87150001-e023-4257-a933-bd35e7b3ca74` | read, notify | read encrypted; CCC read and write encrypted |
| COMMAND | `87150002-e023-4257-a933-bd35e7b3ca74` | write (with response) | write encrypted |

### STATE value (13 bytes)

| Byte | Meaning |
|---|---|
| 0 | Format version. Value 2. |
| 1 | Highest active layer index (position in the keymap order). Same as v1. |
| 2-5 | Active layer mask, 32-bit little-endian. Bit N = layer ID N active. Same as v1. |
| 6 | Central battery percent. 255 = unknown. Same as v1. |
| 7 | Peripheral battery percent. 255 = unknown. Same as v1. |
| 8 | Active BLE profile index, 0-based (the N of `&bt BT_SEL N`). 255 = unknown. |
| 9 | BLE profile count N (ZMK_BLE_PROFILE_COUNT). 0..8. |
| 10 | Paired mask: bit i set = profile i has a bonded host (not open/empty). Bits >= N are 0. |
| 11 | Connected mask: bit i set = profile i has a live BLE connection now. Bits >= N are 0. |
| 12 | Output flags. Bits 0-1: selected transport (0 = none/unknown, 1 = USB, 2 = BLE). Bit 2: USB powered (a cable gives power). Bit 3: USB HID ready (a USB host enumerated the keyboard). Bits 4-7: 0. |

Version 1 was 8 bytes: bytes 0-7 with the same meanings. A host must accept both v1 and v2.

The peripheral sends level 0 when it disconnects. The module then reports 255. A real reading of 0 percent also reports 255.

### STATE update events

The module has no timer and no polling. A change event or a connection callback starts one work item. The work item builds the 13-byte value and notifies only if the value changed.

| Source | Bytes it can change |
|---|---|
| Layer state changed | 1-5 |
| Central battery state changed | 6 |
| Peripheral battery state changed (source 0) | 7 |
| `zmk_ble_active_profile_changed` | 8, 10, 11 |
| Bluetooth `connected` or `disconnected` callback (peripheral role only) | 11 |
| `zmk_endpoint_changed` | 12 (bits 0-1) |
| `zmk_usb_conn_state_changed` (USB builds only) | 12 (bits 2-3) |

- The fork raises `zmk_ble_active_profile_changed` when a bond is added or cleared, because `set_profile_address()` raises it. The module adds no bond callback.
- A connect or disconnect of a profile that is not active raises no event in the fork. For that case, the module uses the Bluetooth connection callbacks (`BT_CONN_CB_DEFINE`).
- The connection callbacks skip the central role. Split peripheral links use that role, so they do not count as profiles.

### COMMAND value (2 bytes)

| Byte | Meaning |
|---|---|
| 0 | Operation: 1 = activate, 2 = deactivate, 3 = set to layer. |
| 1 | Layer ID. Must be less than the number of layers in the keymap. |

Errors:

- Length is not 2: `InvalidAttributeLength`.
- Unknown operation or layer ID out of range: `ValueNotAllowed`.
- Command queue full (4 pending commands): `PrepareQueueFull`.

Valid commands run on the system work queue. They call the keymap with the locking flag set.

## Battery cost

- The module has no timer and no polling.
- Battery events arrive only when a battery level changes.
- Each change event starts one short work item. A host connect or disconnect starts one too. A split peripheral connect or disconnect does not.
- USB status events come from the fork once per status change. Start-of-frame events are not raised.
- The work item builds the value and compares it with the last notified value. It sends a notification only when the 13 bytes changed. A burst of events that leaves the value the same costs one work run and sends nothing.
- A GATT read builds the value directly. It does not use the work item.
- Each build calls `zmk_ble_profile_is_connected()` once per profile (up to 8). Each call searches the connection table.

## Limits

- Layer IDs must be 0 to 31. A build check fails if the keymap has more layers.
- The BLE profile count (`ZMK_BLE_PROFILE_COUNT`) must be 8 or less. A build check fails if it is more.
- The module keeps one notify flag for the central. It does not keep one flag for each connection.
