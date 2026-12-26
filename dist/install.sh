#!/bin/sh
# Installs opald, the udev rule and the systemd unit. Build opald first as yourself, then run this
# as root from the repository root.
set -e
BIN=tools/opald/target/release/opald
if [ ! -x "$BIN" ]; then
    echo "build opald first, as yourself (not root): cargo build --release --manifest-path tools/opald/Cargo.toml" >&2
    exit 1
fi
install -m 755 "$BIN" /usr/local/bin/opald
install -m 644 dist/90-opal.rules /etc/udev/rules.d/90-opal.rules
install -m 644 dist/opald@.service /etc/systemd/system/opald@.service
systemctl daemon-reload
udevadm control --reload
udevadm trigger --subsystem-match=tty --action=add
echo "installed; plugged-in dongles show up as opal-XXXX interfaces (ip -br addr)"
