# Front panel

`frontpanel-alsa` handles the volume and mute buttons and the status LEDs. `/sbin/wembley-frontpanel` keeps
it running. It reads the `gpio-keys-polled` input device and changes the codec's ALSA controls. It opens no
audio stream, never touches the amplifier's pins and writes nothing to flash.

- **Volume up and down** change both `Speaker` channels by 1 dB; a held key repeats. The ceiling is 0 dB,
  or a lower cap given as an argument. The cap applies to the buttons only, not to other programs.
- **Mute** toggles `Speaker Playback Switch` (on means unmuted) when pressed, not on release or repeat.
- **Green LED:** lit while the unit is up and not muted, also when another program changes the switch.
- **Red LED:** lit instead while the amplifier can't play: a latched fault, or cooling after an
  over-temperature trip (`/sys/devices/platform/wembley-amp-live/fault`).
- **Log:** every change of the switch goes to syslog (tag `frontpanel`) and `/tmp/frontpanel.log`:
  `mute button: speaker muted` or `unmuted` for the button, `speaker muted by another program (Snapcast or
  a mixer)` for any other client, and `speaker muted at start` if it starts muted.

`tools/rootfs/build-rootfs.sh` builds it. `--self-test` runs the policy test. Usage:
`frontpanel-alsa [event-device [control-device [max-raw]]]`, by default `/dev/input/event0` and
`/dev/snd/controlC0`. It checks the input device's name and the controls' types before changing anything.
