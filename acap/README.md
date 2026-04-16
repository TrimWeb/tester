# BLE Sensor Client — ACAP

An Axis Camera Application Platform (ACAP) app that scans over BlueZ for
nearby BLE devices advertising the standard Environmental Sensing (0x181A)
or Health Thermometer (0x1809) services, logs the devices it sees, and reads
/ subscribes to temperature (0x2A6E / 0x2A1C) and humidity (0x2A6F)
characteristics.

Because an ACAP is a headless service, the interactive "pick a device from a
list" step is realised by logging the candidates to the system log and
auto-connecting to the first one found. The target can be pinned to a
specific address with the environment variable `BLESENSOR_TARGET_ADDRESS`.

## Requirements

* An Axis camera with a USB Bluetooth adapter exposed through BlueZ, or any
  Axis platform that provides BlueZ over D-Bus.
* ACAP Native SDK (we build with `axisecp/acap-native-sdk`).

## Build

```sh
# Pull the SDK image (choose arch for your device — aarch64 or armv7hf)
docker pull axisecp/acap-native-sdk:12.5.0-aarch64-ubuntu24.04

# Build the .eap package
docker run --rm -v "$(pwd)":/opt/app \
  axisecp/acap-native-sdk:12.5.0-aarch64-ubuntu24.04 \
  -c '. /opt/axis/acapsdk/environment-setup-* && cd /opt/app/app && acap-build .'
```

The resulting `blesensor_1_0_0_aarch64.eap` is uploaded to the camera via the
*Apps* tab in the web UI.

## Runtime

Once installed and started, check the output via **System → Logs → View the
system log** in the camera UI, or via SSH:

```sh
journalctl -t blesensor -f
```

You should see lines like:

```
[blesensor] sensor device: Govee_H5075 (A4:C1:38:xx:xx:xx) at /org/bluez/hci0/dev_A4_C1_38_XX_XX_XX
[blesensor] connecting to /org/bluez/hci0/dev_A4_C1_38_XX_XX_XX
[blesensor] temperature: 22.84 C
[blesensor] humidity:    41.20 %
```
