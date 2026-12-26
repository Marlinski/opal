#!/bin/sh
# Installs opald, the udev rule and the systemd unit. Run as root from the repository root.
set -e
cargo build --release --manifest-path tools/opald/Cargo.toml
install -m 755 tools/opald/target/release/opald /usr/local/bin/opald
install -m 644 dist/90-opal.rules /etc/udev/rules.d/90-opal.rules
install -m 644 dist/opald@.service /etc/systemd/system/opald@.service
systemctl daemon-reload
udevadm control --reload
udevadm trigger --subsystem-match=tty --action=add
echo "installed; plugged-in dongles show up as opal-XXXX interfaces (ip -br addr)"
