# Host CAN setup (one time, run by the user with sudo)

Claude does not run these commands. Hand them to the user.

## Permissions

- Serial ports (`/dev/ttyUSB*`, `/dev/ttyACM*`): the user must be in
  `dialout` (log out and back in after `sudo usermod -aG dialout $USER`).
- `candump`, `cansend` and the HAL tests need no root once the interface
  is UP. Only bringing the interface up or down needs root, and the systemd
  unit below does that.
- Tools: `sudo apt install can-utils`.

## CANable 2.0 with slcan firmware (current bench)

The adapter is a USB serial device (`16d0:117e`, `ttyACM<n>`). `slcand`
turns it into the network interface `can0`.

`/etc/udev/rules.d/90-canable.rules` (only this VID:PID, other USB serial
devices are not touched):

```
ACTION=="add", SUBSYSTEM=="tty", KERNEL=="ttyACM*", ATTRS{idVendor}=="16d0", ATTRS{idProduct}=="117e", TAG+="systemd", ENV{SYSTEMD_WANTS}="slcan@%k.service"
```

`/etc/systemd/system/slcan@.service`:

```
[Unit]
Description=SLCAN adapter on /dev/%I as can0
BindsTo=dev-%i.device
After=dev-%i.device

[Service]
Type=simple
ExecStart=/usr/bin/slcand -F -o -c -s6 /dev/%I can0
ExecStartPost=/bin/sh -c 'for i in 1 2 3 4 5 6 7 8 9 10; do ip link set can0 up && exit 0; sleep 0.3; done; exit 1'
Restart=no

[Install]
WantedBy=multi-user.target
```

What each part does:
- `BindsTo=dev-%i.device`: the unit stops when the adapter is unplugged.
- `slcand -F` runs in the foreground (systemd tracks it). `-o` opens the
  channel, `-c` closes it on exit, and `-s6` sets 500 kbit/s
  (s0=10k s1=20k s2=50k s3=100k s4=125k s5=250k s6=500k s7=800k s8=1M).
- The `ExecStartPost` loop waits until `slcand` has created `can0`, then
  brings it up.

Apply after creating or editing:

```bash
sudo systemctl daemon-reload
sudo udevadm control --reload
sudo udevadm trigger --subsystem-match=tty --action=add
systemctl status 'slcan@ttyACM0.service'
```

The port name can change between plug-ins (`ttyACM1` → `ttyACM0`). If the
unit was started for an old name, its dependency fails. Fix it with
`udevadm trigger`, or start `slcan@ttyACM<current>.service`.

`ip -details link show can0` reports `bitrate 0` with slcan. This is
expected, because the rate lives in the adapter.

Manual, without systemd:

```bash
sudo slcand -o -c -s6 /dev/ttyACM0 can0 && sudo ip link set can0 up
```

## Virtual bus (no hardware)

```bash
sudo modprobe vcan
sudo ip link add dev vcan0 type vcan && sudo ip link set vcan0 up
```

`hal_can_socketcan_tests` uses `vcan0` by default.

## gs_usb adapters (not this bench)

Native SocketCAN adapters (candleLight firmware) need no slcand:

```bash
sudo ip link set can0 type can bitrate 500000 restart-ms 100
sudo ip link set can0 up
```

There is no known gs_usb firmware for the CANable 2.0 (STM32G431), so the
bench stays on slcan.
