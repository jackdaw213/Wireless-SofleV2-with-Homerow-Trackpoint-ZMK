# Host link (hostlink)

hostlink is a ZMK module. It adds a BLE GATT service to the central half. A host can:

- read the layer state and the battery levels,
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

### STATE value (8 bytes)

| Byte | Meaning |
|---|---|
| 0 | Format version. Value 1. |
| 1 | Highest active layer index. This is the position in the keymap order. |
| 2-5 | Active layer mask, 32-bit little-endian. Bit N is set when layer ID N is active. |
| 6 | Central battery level, percent. |
| 7 | Peripheral battery level, percent (source 0, the right half). 255 means unknown. |

The peripheral sends level 0 when it disconnects. The module then reports 255. A real reading of 0 percent also reports 255.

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

The module has no timer and no polling. It sends a notification only when the 8-byte state value changes. Battery events arrive only when a battery level changes. Each event starts one short work item. The work item builds the value and compares it with the last notified value.

## Limits

- Layer IDs must be 0 to 31. A build check fails if the keymap has more layers.
- The module keeps one notify flag for the central. It does not keep one flag for each connection.
