# Wiring

![PN532 wiring](wiring.svg)

The PN532 NFC module plugs into the MaTouch board's Mabee/Grove I2C port, the one connected to IO17 (SDA) and IO18 (SCL). The touch controller is on the same bus.

| Board (Mabee/Grove) | PN532 |
|---|---|
| GND | GND |
| 3V3 | VCC |
| IO17 (SDA) | SDA |
| IO18 (SCL) | SCL |

- Set the PN532's mode switches to I2C: switch 1 ON, switch 2 OFF. The firmware looks for it at address 0x24.
- Power it from 3V3. The common red "PN532 V3" module accepts 3.3 V, and its I2C pull-ups then stay at 3.3 V, which the ESP32-S3 needs.
- IRQ and RSTO stay unconnected: the firmware polls for tags every 200 ms.
- Check the pin names on the board's silkscreen rather than trusting cable colours.

After wiring, the boot log shows `nfc: PN532 firmware ...` instead of `no PN532 found`. `tags` on the console lists learned tags, and `learn <album path or URL>` assigns the last tag read to an album.
