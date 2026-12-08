#!/usr/bin/env bash
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
    echo "Please run as root: sudo bash deploy/systemd/install_people_ui.sh" >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
UNIT_SRC="$SCRIPT_DIR/people-ui.service"
UNIT_DST="/etc/systemd/system/people-ui.service"
ENV_FILE="/etc/people-ui.env"

if [ ! -f "$UNIT_SRC" ]; then
    echo "Unit file not found: $UNIT_SRC" >&2
    exit 1
fi

if [ ! -f "$ENV_FILE" ]; then
    echo "==> Creating $ENV_FILE (Basic Auth credentials for People UI)"
    read -rp "PEOPLE_UI_USER [admin]: " ui_user
    ui_user="${ui_user:-admin}"
    while true; do
        read -rsp "PEOPLE_UI_PASSWORD (min 6 chars): " ui_pass
        echo ""
        if [ "${#ui_pass}" -lt 6 ]; then
            echo "Password too short (need at least 6 characters)." >&2
            continue
        fi
        read -rsp "Confirm PEOPLE_UI_PASSWORD: " ui_pass2
        echo ""
        if [ "$ui_pass" != "$ui_pass2" ]; then
            echo "Passwords do not match, please retry." >&2
            continue
        fi
        break
    done
    read -rp "FACE_STORAGE_DIR [/home/orangepi/faces]: " face_dir
    face_dir="${face_dir:-/home/orangepi/faces}"

    umask 077
    cat > "$ENV_FILE" <<EOF
PEOPLE_UI_USER=$ui_user
PEOPLE_UI_PASSWORD=$ui_pass
FACE_STORAGE_DIR=$face_dir
EOF
    chown root:root "$ENV_FILE"
    chmod 600 "$ENV_FILE"
    echo "==> Wrote $ENV_FILE (chmod 600)"
else
    echo "==> Keeping existing $ENV_FILE (delete or edit it manually to rotate password)"
    chmod 600 "$ENV_FILE"
fi

install -m 644 "$UNIT_SRC" "$UNIT_DST"
systemctl daemon-reload
systemctl enable people-ui.service
systemctl restart people-ui.service

echo ""
echo "==> people-ui.service installed and started:"
systemctl --no-pager --full status people-ui.service || true
echo ""
echo "Useful commands:"
echo "  sudo systemctl status people-ui.service"
echo "  sudo systemctl restart people-ui.service"
echo "  journalctl -u people-ui.service -f"
