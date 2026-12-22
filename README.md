# MAIBENBEN MaiBook X558 Linux driver

Out-of-tree kernel module for the MaiBook X558: one-zone RGB keyboard
backlight, performance-mode button, and hwmon monitoring and fan control.
It is not a generic Uniwill/Tongfang driver. Do not load it alongside
`uniwill_laptop`, which binds to the same WMI device.

Build against the running kernel's headers:

```sh
make -C maibenben-x558 W=1
modinfo maibenben-x558/maibenben_x558.ko
```

See the [driver documentation](maibenben-x558/README.md) for requirements,
installation, sysfs interfaces, and the precautions for manual fan control.

The driver is dual-licensed: choose [MIT](LICENSE) or
[GPL-2.0-only](LICENSE-GPL-2.0). The GPL option lets the kernel module use
GPL-only kernel interfaces.
