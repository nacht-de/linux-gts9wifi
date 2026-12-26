# Linux for the Galaxy Tab S9 Wi-Fi

Kernel tree for the Samsung Galaxy Tab S9 Wi-Fi (SM-X710, gts9wifi), based on
next-20261221. Other Tab S9 models are not supported.

| Branch | |
|---|---|
| `gts9wifi-boot` | boots with Samsung's bootloader, build this one |
| `gts9wifi` | the same without the two changes for the bootloader |

## Hardware

"Mainline" is Linus's tree, "sent" is on the mailing lists. Everything that
isn't missing is in this tree.

| Part | State |
|---|---|
| Storage, microSD | mainline, [supply fix][ufs] sent |
| Wi-Fi, Bluetooth | mainline |
| GPU, video decoder | mainline |
| Buttons, cover switch, vibrator, flash LED | mainline |
| Speakers, microphones | mainline, [fixes][mics] sent |
| Battery level | mainline |
| USB | mainline, device mode only |
| Display | panel driver in mainline, [rest][display] sent |
| Touchscreen | [driver][touch] sent |
| S Pen | [driver][pen] sent |
| Cameras | [driver][camera] sent, no autofocus |
| Charging | up to 15 W, not sent yet |
| USB-C detection, battery temperature | not sent yet |
| Motion and light sensors, compass | not tested |
| 45 W charging | missing |
| USB host, DisplayPort | missing |
| Keyboard cover, grip sensor | missing |
| GPS, fingerprint reader | missing |

The cameras also use [two i2c-qcom-cci fixes][cci] by Birk Skyum and
[a camss fix][camss] by Wenmeng Liu, both are included.

## Building

Use the arm64 defconfig and add:

    CONFIG_BATTERY_SM5714=m
    CONFIG_CHARGER_SM5714=m
    CONFIG_INPUT_GPIO_VIBRA=m
    CONFIG_TOUCHSCREEN_S6SY761=m
    CONFIG_TOUCHSCREEN_WACOM_W9000=m
    CONFIG_TYPEC_SM5714=m
    CONFIG_VIDEO_HI1337=m

Don't leave out the charger. The bootloader can leave charging on, and in Linux
only the charger driver watches the battery.

## Notes

- Don't use the speakers without the [UCM profile][ucm]. They start at the
  highest volume that Samsung uses. Sound also needs an
  [audio topology][topology].
- The GPU, the video decoder and the DSPs need the signed firmware from the
  tablet.
- The battery doesn't charge during suspend.

The patches go upstream through the mailing lists, so please don't open pull
requests.

[ufs]: https://lore.kernel.org/r/20261225-gts9wifi-ufs-phy-supply-v1-1-cd395795714e@dxdmail.cc
[display]: https://lore.kernel.org/r/20261225-gts9wifi-enable-display-v2-0-9753842637b4@dxdmail.cc
[mics]: https://lore.kernel.org/r/20261225-gts9wifi-microphones-v1-0-eb9857ca21d5@dxdmail.cc
[touch]: https://lore.kernel.org/r/20261224-b4-s6sy761-fts1ba90a-v2-0-f6aa24a08f4d@dxdmail.cc
[pen]: https://lore.kernel.org/r/20261108-b4-wacom-w9000-wez01-v1-0-c2b5e3466187@dxdmail.cc
[camera]: https://lore.kernel.org/r/20261226-hi1337-v1-0-0304832682ab@dxdmail.cc
[cci]: https://lore.kernel.org/r/20261201-i2c-qcom-cci-recovery-v2-0-48042f71b624@pm.me
[camss]: https://lore.kernel.org/r/20261218-vfe-fix-v1-1-fc08a3869f4c@oss.qualcomm.com
[topology]: https://github.com/linux-msm/audioreach-topology/pull/100
[ucm]: https://github.com/alsa-project/alsa-ucm-conf/pull/974
