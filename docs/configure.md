# Configuring a unit

The unit is a Snapcast client: it plays what a Snapcast server sends it. The server takes
your sources in (AirPlay, Spotify, files, radio) and streams them, in sync, to every unit.

## 1. The server

Install snapserver 0.35 or later. In `/etc/snapserver.conf`:

```
[stream]
# Your sources. The unit's audio runs at 44.1 kHz with no resampler, and its client has
# no FLAC, Ogg or Opus decoder: stream 44.1 kHz PCM.
source = pipe:///tmp/snapfifo?name=default&sampleformat=44100:16:2&codec=pcm

[streaming_client]
# Volume given to a unit the first time it connects, in percent. Keep it low:
# 30 % is about -26 dB on the speaker outputs.
initial_volume = 30
```

PCM at 44.1 kHz, 16-bit stereo, is about 1.4 Mbit/s per unit.

## 2. The unit

Log in over either Ethernet jack: `ssh root@169.254.1.1` from a PC with a 169.254.x.x
address on the same cable or network, or at the address your DHCP server gave it (it asks
with its hostname, `wembley` unless you set one). The password is `wembley` until you change it: see
[Passwords and SSH keys](#passwords-and-ssh-keys).

The easiest way to change settings is the maintenance tool, from your PC, once your
[SSH key](#passwords-and-ssh-keys) is on the unit:

```
out/manager/wembley-manager-cli config --host root@169.254.1.1 \
    --set HOSTNAME=kitchen --set SNAPCAST_SERVER=192.168.1.10 --reboot
```

For Wi-Fi, add `--set WIFI_SSID="My Network" --set WIFI_COUNTRY=SE --wifi-psk-stdin`, which asks for the
passphrase. The unit refuses a wrong value. **A network change undoes itself** unless it is confirmed within 10
minutes of the restart, which `--reboot` does when the unit answers again at the same address. If it moved to
another address, confirm with `config --host root@<new-address> --confirm`.

The settings live in `/data/wembley.conf`, one `KEY=value` per line. You can also edit it on the unit
(`nano /data/wembley.conf`, then `chmod 600 /data/wembley.conf`), but then nothing undoes a mistake:

```
# The room name: the client's name on the Snapcast server, and the name sent to your DHCP
# server. Default: wembley.
HOSTNAME=kitchen
# wifi or wired: the unit uses one network at a time. Without this line: wifi when
# WIFI_SSID and WIFI_PSK are set, else wired. In wifi mode the jacks still answer on
# 169.254.1.1 for service access, nothing else. If Wi-Fi can't start, the jacks take over.
NETWORK=wifi
# Wi-Fi: 2.4 GHz only. WPA3 when your access point offers it, else WPA2.
# WIFI_SECURITY=wpa3 refuses anything below WPA3.
WIFI_SSID=My Network
WIFI_PSK=my passphrase
#WIFI_SECURITY=wpa3
# Your country, for the channels and power it allows.
WIFI_COUNTRY=SE
# Your server, by name or IPv4 address; :port only if it isn't 1704.
SNAPCAST_SERVER=192.168.1.10
# Optional: delay in ms to line this unit up with other players (default 0).
#SNAPCAST_LATENCY=0
# Optional: a fixed address beside 169.254.1.1 and the DHCP one; ETH_DHCP=off turns wired
# DHCP off.
#ETH1_ADDR=192.168.1.50/24
# Optional: a syslog server that takes RFC 5424 over UDP; :port only if it isn't 514.
#SYSLOG_SERVER=logs.lan
# Optional: your own time server (default pool.ntp.org).
#NTP_SERVER=192.168.1.1
# Optional: only SSH keys, no password login over SSH. Needs a key on the unit.
#SSH_PASSWORD=off
```

`tools/rootfs/README.md` describes every key and what it accepts. Values are taken
literally, to the end of the line. The file holds your Wi-Fi passphrase in plain text, on
the unit's flash.

Reboot (`reboot`). A bad value is logged at boot and ignored, never fatal: SSH on
169.254.1.1 always comes back.

## Passwords and SSH keys

**Your own password:** log in and run `wembley-passwd`. It asks twice, takes 8 to 63 printable ASCII
characters, and applies at once, over SSH and on the serial console. The unit stores only a hash of it, on
`/data`, so updates keep it. `wembley-passwd --reset` brings back the default. The usual `passwd` command
doesn't work, since the root filesystem is read-only.

**An SSH key,** which the maintenance tool needs, from your PC (`ssh-keygen -t ed25519` makes one if you have none):

```
ssh root@169.254.1.1 'umask 077; cat >> /data/ssh/authorized_keys' < ~/.ssh/id_ed25519.pub
```

**Only keys:** once logging in with the key works, turn off password login over SSH. From your PC:

```
out/manager/wembley-manager-cli config --host root@169.254.1.1 --set SSH_PASSWORD=off --reboot
```

This is refused while no usable key is installed. It also undoes itself unless the tool can log in again
within 10 minutes of the restart. The serial console still takes the password.

**Locked out?** Hold the mute button from the moment you plug the unit in until its LED turns green. If the
LED stays dark or turns red, the unit is muted or in a fault: log in anyway. For that
start only, the password is `wembley` again and password login is on. Then set a new password or fix the
key, and restart. Anyone who can touch the unit can do this.

## 3. Check it

- On the server, the unit appears as a client named after `HOSTNAME`.
- On the unit, `cat /tmp/snapclient.log` shows `Connected to ...`.
- Play something. The amplifier powers up when the stream starts, unmutes about 3 s later,
  and powers off 2 minutes after the stream stops.
- Volume and mute from any Snapcast app act on the unit's speaker outputs. The front
  buttons do too.
- The mute button's LED is green while the unit is up and not muted, off while muted, and
  red while the amplifier can't play.

## Notes

- Both speaker pairs carry the same stereo signal. The subwoofer output is silent.
- The Wi-Fi card's regulatory domain, from its EEPROM, may limit the channels further (the
  unit this was developed on allows 1-11 only): `dmesg | grep regdomain`.
- The amplifier shuts down by itself on a supply fault or when it gets too hot (above
  80 °C). After overheating it restarts by itself once every sensor is below 65 °C; after
  a supply fault it stays off until you clear it:
  `echo play > /sys/devices/platform/wembley-amp-live/cmd`. That also turns the amplifier on, so follow it with
  `echo stop > /sys/devices/platform/wembley-amp-live/cmd` if nothing is playing. A fault that was there when the
  unit started needs a restart instead.
- This protection has gaps: see
  [What the protection doesn't cover](hardware.md#what-the-protection-doesnt-cover).
- The unit keeps its log in RAM, in `/tmp/messages`. With `SYSLOG_SERVER` it also sends it
  to your log server, with a status line from `wembley-heartbeat` every 5 minutes; a unit
  whose lines stop is down or cut off. Without `HOSTNAME` it names itself `wembley-` and the
  end of its MAC address there. The unit can reach the server only some 30 s into a boot, so
  it then sends the boot's earlier messages once, with their original times, marked with the
  RFC 5424 MSGID `boot-replay`.
- On Wi-Fi, the unit checks every minute that the router answers, and restarts Wi-Fi, then
  the unit, when it doesn't.
