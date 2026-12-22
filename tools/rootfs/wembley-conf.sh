# The keys of /data/wembley.conf and what each accepts. Sourced by /sbin/wembley-boot, which
# applies them at boot, and /sbin/wembley-config, which edits the file, so both agree on what
# a valid value is. Installed as /lib/wembley/conf.sh. Defines functions only.

# Every key, in the order wembley-config lists them.
CONF_KEYS="HOSTNAME NETWORK ETH_DHCP ETH1_ADDR WIFI_SSID WIFI_PSK WIFI_SECURITY WIFI_COUNTRY
SNAPCAST_SERVER SNAPCAST_LATENCY SYSLOG_SERVER NTP_SERVER SSH_PASSWORD"

valid_hostname() {
	case "$1" in
	'' | -* | *- | *[!A-Za-z0-9-]*) return 1 ;;
	esac
	[ "${#1}" -le 63 ]
}

# Accepts only a.b.c.d/prefix.
valid_addr() (
	case "$1" in
	*/*) ;;
	*) return 1 ;;
	esac
	prefix=${1##*/}
	case "$prefix" in
	'' | *[!0-9]* | ???*) return 1 ;;
	esac
	[ "$prefix" -ge 1 ] && [ "$prefix" -le 32 ] || return 1
	case "${1%/*}" in
	*[!0-9.]* | .* | *. | *..*) return 1 ;;
	esac
	set -f
	IFS=.
	# shellcheck disable=SC2086
	set -- ${1%/*}
	[ "$#" -eq 4 ] || return 1
	for octet in "$@"; do
		case "$octet" in
		????*) return 1 ;;
		esac
		[ "$octet" -le 255 ] || return 1
	done
)

# A hostname or IPv4 address, then an optional :port (1-65535).
valid_server() (
	host=${1%%:*}
	port=
	case "$1" in
	*:*) port=${1#*:} ;;
	esac
	case "$host" in
	'' | [.-]* | *[.-] | *..* | *[!A-Za-z0-9.-]*) return 1 ;;
	esac
	[ "${#host}" -le 253 ] || return 1
	case "$1" in
	*:*)
		case "$port" in
		'' | *[!0-9]* | ??????*) return 1 ;;
		esac
		[ "$port" -ge 1 ] && [ "$port" -le 65535 ] || return 1
		;;
	esac
)

# Milliseconds, 0-1000.
valid_latency() {
	case "$1" in
	'' | *[!0-9]* | ?????*) return 1 ;;
	esac
	[ "$1" -le 1000 ]
}

# 1-32 bytes, anything but a line break (it is written to wpa_supplicant as hex).
valid_ssid() {
	[ -n "$1" ] && [ "$(printf '%s' "$1" | wc -c)" -le 32 ]
}

# A WPA passphrase: 8-63 printable ASCII characters, as WPA2 and WPA3 both allow.
valid_psk() (
	LC_ALL=C
	case "$1" in
	*[!\ -~]*) return 1 ;;
	esac
	[ "${#1}" -ge 8 ] && [ "${#1}" -le 63 ]
)

# conf_check KEY VALUE: 0 if the boot would apply it, 1 if it would ignore the value as invalid,
# 2 for a key it doesn't know.
conf_check() {
	case "$1" in
	HOSTNAME) valid_hostname "$2" ;;
	ETH1_ADDR) valid_addr "$2" ;;
	SNAPCAST_SERVER | SYSLOG_SERVER) valid_server "$2" ;;
	SNAPCAST_LATENCY) valid_latency "$2" ;;
	NTP_SERVER)
		case "$2" in
		*:*) return 1 ;;
		esac
		valid_server "$2"
		;;
	NETWORK)
		case "$2" in
		wifi | wired) ;;
		*) return 1 ;;
		esac
		;;
	ETH_DHCP | SSH_PASSWORD)
		case "$2" in
		on | off) ;;
		*) return 1 ;;
		esac
		;;
	WIFI_SSID) valid_ssid "$2" ;;
	WIFI_PSK) valid_psk "$2" ;;
	WIFI_SECURITY)
		case "$2" in
		auto | wpa3) ;;
		*) return 1 ;;
		esac
		;;
	WIFI_COUNTRY)
		case "$2" in
		[A-Z][A-Z]) ;;
		*) return 1 ;;
		esac
		;;
	*) return 2 ;;
	esac
}

# What the boot logs for an invalid value. Never the value: some keys hold secrets.
conf_invalid_message() {
	case "$1" in
	HOSTNAME) echo "invalid HOSTNAME, keeping the default" ;;
	ETH1_ADDR) echo "invalid ETH1_ADDR, ignoring it" ;;
	SNAPCAST_SERVER) echo "invalid SNAPCAST_SERVER, ignoring it" ;;
	SNAPCAST_LATENCY) echo "invalid SNAPCAST_LATENCY, keeping 0" ;;
	SYSLOG_SERVER) echo "invalid SYSLOG_SERVER, ignoring it" ;;
	NTP_SERVER)
		case "$2" in
		*:*) echo "invalid NTP_SERVER (no port), keeping pool.ntp.org" ;;
		*) echo "invalid NTP_SERVER, keeping pool.ntp.org" ;;
		esac
		;;
	NETWORK) echo "invalid NETWORK, choosing by the Wi-Fi keys" ;;
	ETH_DHCP) echo "invalid ETH_DHCP, keeping on" ;;
	SSH_PASSWORD) echo "invalid SSH_PASSWORD, keeping on" ;;
	WIFI_SSID) echo "invalid WIFI_SSID, ignoring it" ;;
	WIFI_PSK) echo "invalid WIFI_PSK (8-63 printable ASCII characters), ignoring it" ;;
	WIFI_SECURITY) echo "invalid WIFI_SECURITY, keeping auto" ;;
	WIFI_COUNTRY) echo "invalid WIFI_COUNTRY, ignoring it" ;;
	esac
}

# ssh_key_installed DIR: 0 if DIR/authorized_keys holds a whole key on a line of its own, and
# dropbear would read it: it refuses the file if it or the directory is someone else's or
# writable by others. A key with options in front isn't counted.
ssh_key_installed() {
	for f in "$1" "$1/authorized_keys"; do
		# shellcheck disable=SC2046
		set -- "$1" $(ls -ldnL "$f" 2>/dev/null)
		case "${2-}" in
		'' | ?????w* | ????????w*) return 1 ;;
		esac
		[ "$4" = 0 ] || [ "$4" = "$(id -u)" ] || return 1
	done
	grep -Eq '^(ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAI[A-Za-z0-9+/]{43}|ssh-rsa AAAAB3NzaC1yc2E[A-Za-z0-9+/]{200,}|ecdsa-sha2-nistp(256|384|521) AAAAE2VjZHNhLXNoYTItbmlzdH[A-Za-z0-9+/]{100,})' "$1/authorized_keys"
}

# Keys whose value is never shown.
conf_secret() {
	[ "$1" = WIFI_PSK ]
}

# Keys that decide how the unit is reached: a wrong value can cut it off the network.
# (ETH1_ADDR is only added beside the bench address, so it can't.)
conf_network() {
	case "$1" in
	NETWORK | ETH_DHCP | WIFI_SSID | WIFI_PSK | WIFI_SECURITY | WIFI_COUNTRY | SSH_PASSWORD) return 0 ;;
	esac
	return 1
}
