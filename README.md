# DaVinci Resolve "Open File Location" Fix for Linux

An `LD_PRELOAD` library that fixes DaVinci Resolve's broken "Open File Location" feature on Linux. Instead of just opening the parent directory, it opens your file manager with the **file highlighted/selected** — just like Windows Explorer does.

https://github.com/user-attachments/assets/placeholder.mp4

## The Problem

When you right-click a media clip in Resolve's Media Pool and select **"Open File Location"**, Resolve strips the filename and only opens the parent directory:

```
# What Resolve does internally:
QDir dir("/path/to/your/video.mp4");
dir.cdUp();  // strips filename → "/path/to/your/"
system("xdg-open '/path/to/your/' &");  // opens directory, file NOT highlighted
```

This is a known limitation on Linux — Resolve's `RevealInOSBrowser()` function uses `QDir::cdUp()` to navigate to the parent directory before calling `xdg-open`, discarding the filename entirely.

## The Solution

This library uses two techniques to fix it:

1. **GOT-patches `QDir::cdUp()`** to capture the full file path *before* Resolve strips the filename
2. **Hooks `system()`** to intercept the `xdg-open` call and replace it with `dolphin --select` (which highlights the file)

Additional fallback strategies scan `/proc/self/fd` and `/proc/self/maps` to find the file if the GOT hook misses.

## Installation

### Quick Install

```bash
./install.sh
```

Then **log out and log back in** (or just run Resolve from terminal with the launcher).

### Manual Install

```bash
# Build
gcc -shared -fPIC -o resolve-openurl-fix.so resolve-openurl-fix.c \
    -ldl -Wl,--version-script=resolve-openurl-fix.map -Wall -rdynamic

# Install library
mkdir -p ~/.local/lib
cp resolve-openurl-fix.so ~/.local/lib/

# Create launcher script
mkdir -p ~/.local/bin
cat > ~/.local/bin/resolve-launcher.sh << 'EOF'
#!/bin/bash
export LD_PRELOAD="${LD_PRELOAD:+$LD_PRELOAD:}$HOME/.local/lib/resolve-openurl-fix.so"
exec /opt/resolve/bin/resolve "$@"
EOF
chmod +x ~/.local/bin/resolve-launcher.sh

# Create desktop override (so clicking the Resolve icon uses the launcher)
mkdir -p ~/.local/share/applications
cat > ~/.local/share/applications/com.blackmagicdesign.resolve.desktop << EOF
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
EOF
```

## File Manager Support

Currently supports **Dolphin** (KDE). The library launches `dolphin --select <file>` with a cleaned environment (strips `LD_PRELOAD`, `LD_LIBRARY_PATH`, and Qt plugin paths that Resolve injects).

To add support for other file managers, modify the `launch_file_manager()` function in `resolve-openurl-fix.c`:

| File Manager | Command |
|---|---|
| **Dolphin** (KDE) | `dolphin --select '/path/to/file'` (current default) |
| **Nautilus** (GNOME) | `nautilus --select '/path/to/file'` |
| **Thunar** (XFCE) | `thunar '/path/to/directory'` (no `--select` support) |
| **Nemo** (Cinnamon) | `nemo '/path/to/file'` |
| **PCManFM** (LXDE) | `pcmanfm '/path/to/directory'` |

## Debugging

```bash
# Watch the debug log in real time
tail -f /tmp/resolve-openurl-debug.log

# Check the library loaded and GOT patches applied
grep "GOT:" /tmp/resolve-openurl-debug.log
# Expected: GOT: cdUp=3 | absPath=... path=... ...

# Check if the cdUp hook fires (right-click a FILE, not a folder)
grep "cdUp" /tmp/resolve-openurl-debug.log

# Check what system() calls are intercepted
grep "INTERCEPTED" /tmp/resolve-openurl-debug.log
```

## How It Works (Technical Details)

### Architecture

```
┌─────────────────────────────────────────────────────┐
│ DaVinci Resolve                                     │
│                                                     │
│  RevealInOSBrowser(filePath, isDirectory)            │
│    │                                                │
│    ├─ QDir dir(filePath)                            │
│    ├─ dir.cdUp()  ◄── GOT-patched: captures path   │
│    ├─ path = dir.path()                             │
│    └─ system("xdg-open '" + path + "' &")           │
│              │                                      │
│              ▼                                      │
│       hooked system()  ◄── LD_PRELOAD interposition │
│         │                                           │
│         ├─ Uses captured file path from cdUp hook   │
│         ├─ Falls back to /proc/self/fd scan         │
│         ├─ Falls back to /proc/self/maps scan       │
│         └─ Launches: dolphin --select <file>        │
└─────────────────────────────────────────────────────┘
```

### Key Techniques

**1. `system()` Hook via Symbol Versioning**

Standard `LD_PRELOAD` interposition using GCC's `.symver` directive to override `system@GLIBC_2.2.5`:

```c
int __hook_system(const char *command);
__asm__(".symver __hook_system, system@@GLIBC_2.2.5");
```

**2. GOT Patching for `QDir::cdUp()`**

Simple LD_PRELOAD can only intercept PLT calls from other libraries. To hook calls *within* the Resolve binary itself, we rewrite the GOT (Global Offset Table) at runtime:

1. `dl_iterate_phdr()` iterates all loaded ELF objects
2. Parse `PT_DYNAMIC` segment to find `DT_JMPREL` (PLT relocations), `DT_SYMTAB`, `DT_STRTAB`
3. Match symbol name `_ZN4QDir4cdUpEv` → `mprotect` the GOT page → overwrite with hook address
4. Save original function pointer for passthrough after capturing the path

**3. Qt5 Internal Struct Access**

`QByteArray::constData()`, `~QString()`, and `~QByteArray()` are **inline** in Qt5 — no exported symbol exists, so `dlsym` returns NULL. We access the data directly using Qt5's internal `QArrayData` layout:

```c
// Qt5 QArrayData layout (x86-64):
//   offset 0:  int ref          (atomic refcount, -1 = static)
//   offset 4:  int size
//   offset 8:  uint alloc:31 + capacityReserved:1
//   offset 12: [padding]
//   offset 16: ptrdiff_t offset (data at (char*)this + offset)

typedef struct {
    int ref; int size; unsigned alloc_bits; int _pad; long offset;
} Qt5ArrayData;

// constData() equivalent:
Qt5ArrayData *d = *(Qt5ArrayData **)qbytearray_ptr;
const char *data = (const char *)d + d->offset;
```

**4. Qt5 ABI for Return-by-Value**

Qt5 follows the Itanium C++ ABI. Non-trivially-copyable types (QString, QByteArray, QDir) are returned via a hidden first parameter:

```c
// Source: QString QDir::path() const;
// ABI:   void QDir::path(QString *result, const QDir *this);
```

## Tested With

- DaVinci Resolve 19 (Free & Studio) on Linux x86-64
- KDE Plasma 6 with Dolphin
- Ubuntu / Kubuntu / Fedora KDE

## Limitations

- Resolve must be launched via the launcher script (or desktop file override) for the LD_PRELOAD to take effect
- Only works with Dolphin out of the box (see File Manager Support above for adding others)
- When right-clicking a **folder** (not a file) in Media Pool, `QDir::cdUp()` is not called (Resolve skips it for directories), so the hook doesn't fire — the directory opens normally without file selection, which is the correct behavior

## License

MIT
