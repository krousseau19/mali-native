#!/bin/sh
# Reproducible installer / updater for native ChromeOS libmali Vulkan (headless/compute)
# inside Arch Linux ARM (Chard), without modifying /opt or Virtio-GPU Venus.
set -eu

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
DEST_DIR="/usr/local/lib/mali-native"
BIN_PATH="/usr/local/bin/mali-vk"

LIBMALI_SRC="$(ls /opt/libmali/libmali.so.* 2>/dev/null | head -n 1 || true)"
if [ -z "$LIBMALI_SRC" ] || [ ! -f "$LIBMALI_SRC" ]; then
    echo "Error: /opt/libmali/libmali.so.* not found" >&2
    exit 1
fi
LIBMALI_BASE="$(basename "$LIBMALI_SRC")"

for dep in /opt/usr/lib64/libc++.so.1.0 /opt/usr/lib64/libc++abi.so.1.0; do
    if [ ! -f "$dep" ]; then
        echo "Error: missing $dep" >&2
        exit 1
    fi
done

for tool in patchelf python3; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "Error: required tool '$tool' not found in PATH" >&2
        exit 1
    fi
done

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

cp "$LIBMALI_SRC" "$TMP_DIR/$LIBMALI_BASE"
cp /opt/usr/lib64/libc++.so.1.0 "$TMP_DIR/libc++.so.1.0"
cp /opt/usr/lib64/libc++abi.so.1.0 "$TMP_DIR/libc++abi.so.1.0"

patchelf --set-rpath "\$ORIGIN:$DEST_DIR" \
    "$TMP_DIR/$LIBMALI_BASE" \
    "$TMP_DIR/libc++.so.1.0" \
    "$TMP_DIR/libc++abi.so.1.0"

python3 "$SCRIPT_DIR/add_dt_relr_abi.py" \
    "$TMP_DIR/$LIBMALI_BASE" \
    "$TMP_DIR/libc++.so.1.0" \
    "$TMP_DIR/libc++abi.so.1.0"

cat > "$TMP_DIR/mali_icd.json" <<EOF
{
    "file_format_version": "1.0.0",
    "ICD": {
        "library_path": "$DEST_DIR/$LIBMALI_BASE",
        "api_version": "1.4.0"
    }
}
EOF

sudo mkdir -p "$DEST_DIR"
sudo cp "$TMP_DIR/$LIBMALI_BASE" "$TMP_DIR/libc++.so.1.0" "$TMP_DIR/libc++abi.so.1.0" \
    "$TMP_DIR/mali_icd.json" "$SCRIPT_DIR/add_dt_relr_abi.py" "$DEST_DIR/"
sudo ln -sf "$LIBMALI_BASE" "$DEST_DIR/libmali.so.0"
sudo ln -sf libc++.so.1.0 "$DEST_DIR/libc++.so.1"
sudo ln -sf libc++abi.so.1.0 "$DEST_DIR/libc++abi.so.1"
sudo chmod 755 "$DEST_DIR/$LIBMALI_BASE" "$DEST_DIR/libc++.so.1.0" "$DEST_DIR/libc++abi.so.1.0" "$DEST_DIR/add_dt_relr_abi.py"
sudo chmod 644 "$DEST_DIR/mali_icd.json"

sudo cp "$SCRIPT_DIR/mali-vk" "$BIN_PATH"
sudo chmod 755 "$BIN_PATH"

echo "Installed native Mali Vulkan ICD to $DEST_DIR ($LIBMALI_BASE)"
echo "Wrapper installed at $BIN_PATH (Virtio-GPU Venus remains the default)."
