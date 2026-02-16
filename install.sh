#!/bin/bash
set -e

echo "=== DaVinci Resolve 'Open File Location' Fix ==="
echo ""

# Check Resolve is installed
if [ ! -f /opt/resolve/bin/resolve ]; then
    echo "ERROR: DaVinci Resolve not found at /opt/resolve/bin/resolve"
    exit 1
fi

# Check for gcc
if ! command -v gcc &>/dev/null; then
    echo "ERROR: gcc not found. Install it with:"
    echo "  sudo apt install gcc   # Debian/Ubuntu"
    echo "  sudo dnf install gcc   # Fedora"
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

echo "[1/4] Building library..."
gcc -shared -fPIC \
    -o "$SCRIPT_DIR/resolve-openurl-fix.so" \
    "$SCRIPT_DIR/resolve-openurl-fix.c" \
    -ldl -Wl,--version-script="$SCRIPT_DIR/resolve-openurl-fix.map" \
    -Wall -rdynamic
echo "  Built resolve-openurl-fix.so"

echo "[2/4] Installing library..."
mkdir -p ~/.local/lib
cp "$SCRIPT_DIR/resolve-openurl-fix.so" ~/.local/lib/
echo "  Installed to ~/.local/lib/resolve-openurl-fix.so"

echo "[3/4] Creating launcher script..."
mkdir -p ~/.local/bin
cat > ~/.local/bin/resolve-launcher.sh << 'EOF'
#!/bin/bash
export LD_PRELOAD="${LD_PRELOAD:+$LD_PRELOAD:}$HOME/.local/lib/resolve-openurl-fix.so"
exec /opt/resolve/bin/resolve "$@"
EOF
chmod +x ~/.local/bin/resolve-launcher.sh
echo "  Created ~/.local/bin/resolve-launcher.sh"

echo "[4/4] Creating desktop file override..."
mkdir -p ~/.local/share/applications
cat > ~/.local/share/applications/com.blackmagicdesign.resolve.desktop << DESKTOP
[Desktop Entry]
Name=DaVinci Resolve
GenericName=Video Editor
Comment=Professional video editing, color correction, and audio post production
Exec=$HOME/.local/bin/resolve-launcher.sh %u
Icon=/opt/resolve/graphics/DV_Resolve.png
Terminal=false
Type=Application
Categories=AudioVideo;Video;
MimeType=application/x-resolveproj;
StartupWMClass=resolve
DESKTOP
echo "  Created desktop file override"

echo ""
echo "=== Done! ==="
echo ""
echo "To use: launch Resolve from your application menu or run:"
echo "  ~/.local/bin/resolve-launcher.sh"
echo ""
echo "Debug log: /tmp/resolve-openurl-debug.log"
echo ""
echo "To uninstall:"
echo "  rm ~/.local/lib/resolve-openurl-fix.so"
echo "  rm ~/.local/bin/resolve-launcher.sh"
echo "  rm ~/.local/share/applications/com.blackmagicdesign.resolve.desktop"
