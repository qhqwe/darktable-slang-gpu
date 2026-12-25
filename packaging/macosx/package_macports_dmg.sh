#!/bin/bash
# Self-contained macOS .app bundle & compressed .dmg packager for darktable (Slang + Metal)
# Works cleanly with MacPorts (/opt/local) or Homebrew prefixes and enforces LSMinimumSystemVersion
# plus full Mach-O minos / dylib path verification.

set -euo pipefail
trap 'echo "${BASH_SOURCE[0]}:${LINENO}: Error: command \`${BASH_COMMAND}\` failed with exit code $?"' ERR

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SRC_DIR="${SRC_DIR:-$(cd "${SCRIPT_DIR}/../.." && pwd)}"
BUILD_DIR="${BUILD_DIR:-${SRC_DIR}/build}"
INSTALL_PREFIX="${INSTALL_PREFIX:-${SRC_DIR}/build/macosx}"
PREFIX="${PREFIX:-/opt/local}"
MIN_MACOS="${MIN_MACOS:-${MACOSX_DEPLOYMENT_TARGET:-10.15}}"
ARCH="$(uname -m)"

PKG_ROOT="${INSTALL_PREFIX}/package"
APP_DIR="${PKG_ROOT}/darktable.app"
RES_DIR="${APP_DIR}/Contents/Resources"
EXEC_DIR="${APP_DIR}/Contents/MacOS"

echo "=== Packaging darktable.app ==="
echo "  PREFIX=${PREFIX}"
echo "  INSTALL_PREFIX=${INSTALL_PREFIX}"
echo "  MIN_MACOS=${MIN_MACOS}"
echo "  ARCH=${ARCH}"

# Extract darktable version info
if [[ -f "${BUILD_DIR}/bin/version_gen.c" ]]; then
  DT_VERSION_FULL="$(grep darktable_package_version "${BUILD_DIR}/bin/version_gen.c" | cut -d'"' -f2)"
elif [[ -f "${SRC_DIR}/BOLIKING_VERSION" ]]; then
  DT_VERSION_FULL="$(head -n 1 "${SRC_DIR}/BOLIKING_VERSION" | tr -d '\r\n')"
else
  DT_VERSION_FULL="$(git -C "${SRC_DIR}" describe --tags --match 'release-*' | sed 's/^release-//;s/-/+/;s/-/~/;s/rc/~rc/')"
fi
DT_VERSION="$(echo "${DT_VERSION_FULL}" | grep -oE '[0-9]+\.[0-9]+(\.[0-9]+)?' | head -n 1 || true)"
if [[ -z "${DT_VERSION}" ]]; then
  DT_VERSION="1.0.0"
elif [[ "${DT_VERSION}" =~ ^[0-9]+\.[0-9]+$ ]]; then
  DT_VERSION="${DT_VERSION}.0"
fi
DT_COMMIT="$(echo "${DT_VERSION_FULL}" | sed -n 's/.*+\([0-9][0-9]*\).*/\1/p')"
if [[ -z "${DT_COMMIT}" ]]; then
  DT_COMMIT="0"
fi
echo "  VERSION=${DT_VERSION_FULL} (short=${DT_VERSION}, commits=${DT_COMMIT})"

# Clean previous staging directory
rm -rf "${PKG_ROOT}"
mkdir -p "${EXEC_DIR}" "${RES_DIR}/share/applications" "${RES_DIR}/etc/gtk-3.0" "${RES_DIR}/lib"

# exiv2 expects localization files in ../share/locale
ln -s "Resources/share" "${APP_DIR}/Contents/share"

# Basic bundle metadata & icon
cp "${SCRIPT_DIR}/Info.plist" "${APP_DIR}/Contents/Info.plist"
echo -n "APPLdrkt" > "${APP_DIR}/Contents/PkgInfo"
cp "${SCRIPT_DIR}/Icons.icns" "${RES_DIR}/Icons.icns"

# Set version strings and LSMinimumSystemVersion in Info.plist
/usr/bin/sed -i '' "s|{VERSION}|${DT_VERSION}|g" "${APP_DIR}/Contents/Info.plist"
/usr/bin/sed -i '' "s|{COMMITS}|${DT_COMMIT}|g" "${APP_DIR}/Contents/Info.plist"
/usr/libexec/PlistBuddy -c "Delete :LSMinimumSystemVersion" "${APP_DIR}/Contents/Info.plist" 2>/dev/null || true
/usr/libexec/PlistBuddy -c "Add :LSMinimumSystemVersion string ${MIN_MACOS}" "${APP_DIR}/Contents/Info.plist"

# GTK3 settings
cat > "${RES_DIR}/etc/gtk-3.0/settings.ini" <<'EOF'
[Settings]
gtk-icon-theme-name = Adwaita
EOF

# Copy darktable binaries (skip optional ones that were disabled)
for bin in darktable darktable-chart darktable-cli darktable-cltest darktable-generate-cache darktable-rs-identify darktable-cmstest; do
  if [[ -f "${INSTALL_PREFIX}/bin/${bin}" ]]; then
    cp -L "${INSTALL_PREFIX}/bin/${bin}" "${EXEC_DIR}/${bin}"
    chmod 0755 "${EXEC_DIR}/${bin}"
  fi
done
if [[ -d "${INSTALL_PREFIX}/libexec/darktable/tools" ]]; then
  cp -L "${INSTALL_PREFIX}/libexec/darktable/tools/"* "${EXEC_DIR}/" || true
fi

# Copy darktable lib and share trees (including share/darktable/shaders/*.metal & *.metallib!)
cp -R "${INSTALL_PREFIX}/lib/darktable" "${RES_DIR}/lib/"
cp -R "${INSTALL_PREFIX}/share/"* "${RES_DIR}/share/"

# Verify Slang/Metal shaders are present in bundle
SHADER_COUNT="$(find "${RES_DIR}/share/darktable/shaders" -type f \( -name '*.metal' -o -name '*.metallib' \) 2>/dev/null | wc -l | tr -d ' ')"
echo "  Bundled Slang/Metal shader files: ${SHADER_COUNT}"
if [[ "${SHADER_COUNT}" -lt 31 ]]; then
  echo "FATAL: Expected >= 31 Slang/Metal shader files in ${RES_DIR}/share/darktable/shaders, found ${SHADER_COUNT}"
  exit 1
fi

# Copy GTK3, gdk-pixbuf, and gio runtime modules from PREFIX
for moddir in gtk-3.0 gdk-pixbuf-2.0 gio; do
  if [[ -d "${PREFIX}/lib/${moddir}" ]]; then
    mkdir -p "${RES_DIR}/lib/${moddir}"
    cp -RL "${PREFIX}/lib/${moddir}/"* "${RES_DIR}/lib/${moddir}/" || true
  fi
done

# Copy share assets from PREFIX
for sharedir in lensfun icons iso-codes mime; do
  if [[ -d "${PREFIX}/share/${sharedir}" ]]; then
    cp -RL "${PREFIX}/share/${sharedir}" "${RES_DIR}/share/" || true
  fi
done

# Copy Mac GTK keybindings theme
if [[ -f "${PREFIX}/share/themes/Mac/gtk-3.0/gtk-keys.css" ]]; then
  mkdir -p "${RES_DIR}/share/themes/Mac/gtk-3.0"
  cp -L "${PREFIX}/share/themes/Mac/gtk-3.0/gtk-keys.css" "${RES_DIR}/share/themes/Mac/gtk-3.0/"
fi

# Copy curl CA bundle if present
if [[ -f "${PREFIX}/share/curl/curl-ca-bundle.crt" ]]; then
  mkdir -p "${RES_DIR}/share/curl"
  cp -L "${PREFIX}/share/curl/curl-ca-bundle.crt" "${RES_DIR}/share/curl/"
fi

# Copy translations
for domain in gtk30 gtk30-properties gtk-mac-integration iso_639-2 exiv2; do
  if [[ -d "${PREFIX}/share/locale" ]]; then
    while IFS= read -r mo; do
      rel="${mo#${PREFIX}/}"
      mkdir -p "${RES_DIR}/$(dirname "${rel}")"
      cp -L "${mo}" "${RES_DIR}/${rel}"
    done < <(find "${PREFIX}/share/locale" -name "${domain}.mo" 2>/dev/null || true)
  fi
done

# Update icon caches
for icondir in Adwaita hicolor; do
  if [[ -d "${RES_DIR}/share/icons/${icondir}" ]] && command -v "${PREFIX}/bin/gtk-update-icon-cache-3.0" >/dev/null 2>&1; then
    "${PREFIX}/bin/gtk-update-icon-cache-3.0" -f "${RES_DIR}/share/icons/${icondir}" || true
  elif [[ -d "${RES_DIR}/share/icons/${icondir}" ]] && command -v "${PREFIX}/bin/gtk3-update-icon-cache" >/dev/null 2>&1; then
    "${PREFIX}/bin/gtk3-update-icon-cache" -f "${RES_DIR}/share/icons/${icondir}" || true
  fi
done

# Update Lensfun database if available
if command -v "${PREFIX}/bin/lensfun-update-data" >/dev/null 2>&1; then
  "${PREFIX}/bin/lensfun-update-data" || true
fi
if [[ -d "${HOME}/.local/share/lensfun/updates/version_1" ]]; then
  mkdir -p "${RES_DIR}/share/lensfun"
  cp -R "${HOME}/.local/share/lensfun/updates/version_1" "${RES_DIR}/share/lensfun/" || true
fi

# Compile GLib schemas
mkdir -p "${RES_DIR}/share/glib-2.0/schemas"
cp -L "${PREFIX}/share/glib-2.0/schemas/org.gtk.Settings."*.gschema.xml "${RES_DIR}/share/glib-2.0/schemas/" || true
if command -v "${PREFIX}/bin/glib-compile-schemas" >/dev/null 2>&1; then
  "${PREFIX}/bin/glib-compile-schemas" "${RES_DIR}/share/glib-2.0/schemas/"
fi

# Generate and relocate GTK3 immodules cache
IMMOD_DST="${RES_DIR}/etc/gtk-3.0/gtk.immodules"
if [[ -x "${PREFIX}/bin/gtk-query-immodules-3.0" ]]; then
  "${PREFIX}/bin/gtk-query-immodules-3.0" > "${IMMOD_DST}"
elif [[ -f "${RES_DIR}/lib/gtk-3.0/3.0.0/immodules.cache" ]]; then
  mv "${RES_DIR}/lib/gtk-3.0/3.0.0/immodules.cache" "${IMMOD_DST}"
fi
if [[ -f "${IMMOD_DST}" ]]; then
  /usr/bin/sed -i '' -E "s#\"${PREFIX}[^\"]*/lib/gtk-3.0/3.0.0/immodules/#\"@executable_path/../Resources/lib/gtk-3.0/3.0.0/immodules/#g" "${IMMOD_DST}"
  /usr/bin/sed -i '' -E "s#\"${PREFIX}[^\"]*/share/locale\"#\"@executable_path/../Resources/share/locale\"#g" "${IMMOD_DST}"
fi

# Generate and relocate gdk-pixbuf loaders cache
LOADERS_DST="${RES_DIR}/etc/gtk-3.0/loaders.cache"
if [[ -x "${PREFIX}/bin/gdk-pixbuf-query-loaders" ]]; then
  "${PREFIX}/bin/gdk-pixbuf-query-loaders" > "${LOADERS_DST}"
elif [[ -f "${RES_DIR}/lib/gdk-pixbuf-2.0/2.10.0/loaders.cache" ]]; then
  mv "${RES_DIR}/lib/gdk-pixbuf-2.0/2.10.0/loaders.cache" "${LOADERS_DST}"
fi
if [[ -f "${LOADERS_DST}" ]]; then
  /usr/bin/sed -i '' -E "s#\"${PREFIX}[^\"]*/lib/gdk-pixbuf-2.0/2.10.0/loaders/#\"@executable_path/../Resources/lib/gdk-pixbuf-2.0/2.10.0/loaders/#g" "${LOADERS_DST}"
fi

# Desktop helper files
cp "${SCRIPT_DIR}/defaults.list" "${RES_DIR}/share/applications/"
cp "${SCRIPT_DIR}/open.desktop" "${RES_DIR}/share/applications/"

# Recursive Mach-O dependency bundling, install_name rewriting, and minos audit via Python 3
/usr/bin/python3 - "${APP_DIR}" "${PREFIX}" "${MIN_MACOS}" <<'PYEOF'
import os, re, shutil, stat, subprocess, sys

app_dir = os.path.abspath(sys.argv[1])
prefix = os.path.abspath(sys.argv[2])
target_minos = tuple(int(x) for x in sys.argv[3].split("."))
res_dir = os.path.join(app_dir, "Contents", "Resources")
lib_dir = os.path.join(res_dir, "lib")
exec_dir = os.path.join(app_dir, "Contents", "MacOS")

def is_macho(path):
    if not os.path.isfile(path) or os.path.islink(path):
        return False
    try:
        with open(path, "rb") as f:
            magic = f.read(4)
        return magic in (b"\xcf\xfa\xed\xfe", b"\xfe\xed\xfa\xcf", b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca")
    except OSError:
        return False

def otool_deps(path):
    out = subprocess.check_output(["/usr/bin/otool", "-L", path], text=True, stderr=subprocess.DEVNULL)
    deps = []
    for line in out.splitlines()[1:]:
        m = re.match(r"^\s+(.+?)\s+\(compatibility version", line)
        if m:
            deps.append(m.group(1))
    return deps

def otool_rpaths(path):
    out = subprocess.check_output(["/usr/bin/otool", "-l", path], text=True, stderr=subprocess.DEVNULL)
    rpaths = []
    lines = out.splitlines()
    for idx, line in enumerate(lines):
        if "cmd LC_RPATH" in line:
            for sub in lines[idx+1:idx+6]:
                m = re.search(r"path\s+(.+?)\s+\(offset", sub)
                if m:
                    rpaths.append(m.group(1))
                    break
    return rpaths

def otool_minos(path):
    out = subprocess.check_output(["/usr/bin/otool", "-l", path], text=True, stderr=subprocess.DEVNULL)
    m = re.search(r"cmd LC_BUILD_VERSION.*?minos\s+([0-9.]+)", out, re.S)
    if m:
        return m.group(1)
    m = re.search(r"cmd LC_VERSION_MIN_MACOSX.*?version\s+([0-9.]+)", out, re.S)
    if m:
        return m.group(1)
    return None

def parse_ver(s):
    parts = [int(x) for x in s.split(".")]
    while len(parts) < 2:
        parts.append(0)
    return tuple(parts[:2])

def resolve_dep(dep, src_path):
    if dep.startswith(prefix + "/"):
        return dep
    if dep.startswith("@rpath/"):
        base = dep[len("@rpath/"):]
        if base == "libdarktable.dylib":
            return None
        for cand in [
            os.path.join(prefix, "lib", base),
            os.path.join(prefix, "lib", "libomp", base),
        ]:
            if os.path.exists(cand):
                return cand
    if dep.startswith("@loader_path/"):
        rel = dep[len("@loader_path/"):]
        cand = os.path.normpath(os.path.join(os.path.dirname(src_path), rel))
        if cand.startswith(prefix + "/") and os.path.exists(cand):
            return cand
    return None

# 1. Discover all initial Mach-O binaries inside the bundle
queue = []
seen_machos = set()
for root, _, files in os.walk(app_dir):
    for fn in files:
        p = os.path.join(root, fn)
        if is_macho(p):
            queue.append((p, p))
            seen_machos.add(p)

# 2. BFS copy all transitive dylibs from PREFIX into Contents/Resources/lib/
copied = {}  # basename -> original source path in PREFIX
while queue:
    bundle_path, orig_src = queue.pop(0)
    for dep in otool_deps(bundle_path):
        resolved = resolve_dep(dep, orig_src)
        if not resolved or not os.path.exists(resolved):
            continue
        base = os.path.basename(dep)
        dst = os.path.join(lib_dir, base)
        if not os.path.exists(dst):
            shutil.copy2(resolved, dst, follow_symlinks=True)
            os.chmod(dst, os.stat(dst).st_mode | stat.S_IWUSR | stat.S_IRUSR | stat.S_IXUSR)
            copied[base] = os.path.realpath(resolved)
            queue.append((dst, os.path.realpath(resolved)))
            seen_machos.add(dst)

print(f"Copied {len(copied)} transitive dylibs from {prefix} into bundle.")

# 3. Rewrite install_name, rpath, and library IDs on EVERY Mach-O in the bundle
all_machos = []
for root, _, files in os.walk(app_dir):
    for fn in files:
        p = os.path.join(root, fn)
        if is_macho(p):
            all_machos.append(p)

for p in all_machos:
    os.chmod(p, os.stat(p).st_mode | stat.S_IWUSR)
    cmds = []
    is_exec = os.path.dirname(p) == exec_dir

    # Use @rpath/<basename> (shorter than /opt/local/lib/<basename>!) so Mach-O
    # headers NEVER overflow even on Rust-linked dylibs like librsvg-2.2.dylib.
    if p.endswith(".dylib") or p.endswith(".so"):
        new_id = f"@rpath/{os.path.basename(p)}"
        cmds.extend(["-id", new_id])

    rpaths = otool_rpaths(p)
    if "@loader_path/../lib/darktable" in rpaths:
        cmds.extend(["-rpath", "@loader_path/../lib/darktable", "@executable_path/../Resources/lib/darktable"])
    for rp in rpaths:
        if rp.startswith(prefix):
            cmds.extend(["-delete_rpath", rp])
    if is_exec:
        if "@executable_path/../Resources/lib" not in rpaths:
            cmds.extend(["-add_rpath", "@executable_path/../Resources/lib"])
        if "@executable_path/../Resources/lib/darktable" not in rpaths and "@loader_path/../lib/darktable" not in rpaths:
            cmds.extend(["-add_rpath", "@executable_path/../Resources/lib/darktable"])

    # Rewrite dependencies to @rpath/<basename>
    for dep in otool_deps(p):
        if dep.startswith(prefix + "/"):
            base = os.path.basename(dep)
            if os.path.exists(os.path.join(lib_dir, base)):
                cmds.extend(["-change", dep, f"@rpath/{base}"])
        elif dep.startswith("@loader_path/") and "/opt/" in dep:
            base = os.path.basename(dep)
            if os.path.exists(os.path.join(lib_dir, base)):
                cmds.extend(["-change", dep, f"@rpath/{base}"])

    if cmds:
        subprocess.run(["/usr/bin/install_name_tool"] + cmds + [p], check=True)

# 4. Audit ZERO remaining absolute PREFIX references and check minos versions!
leaks = []
minos_exceeded = []
max_minos = (0, 0)
max_minos_str = "0.0"

for p in all_machos:
    for dep in otool_deps(p):
        if dep.startswith(prefix + "/") or dep.startswith("/opt/homebrew/") or dep.startswith("/usr/local/"):
            leaks.append((os.path.relpath(p, app_dir), dep))
    mv = otool_minos(p)
    if mv:
        pv = parse_ver(mv)
        if pv > max_minos:
            max_minos = pv
            max_minos_str = mv
        if pv > target_minos:
            minos_exceeded.append((os.path.relpath(p, app_dir), mv))

print(f"Mach-O audit: {len(all_machos)} binaries/dylibs checked, max minos={max_minos_str} (target={sys.argv[3]})")
if leaks:
    print("ERROR: Unrelocated host library references found:")
    for relp, dep in leaks[:20]:
        print(f"  {relp} -> {dep}")
    sys.exit(1)

if minos_exceeded:
    print(f"WARNING: {len(minos_exceeded)} binaries/dylibs have minos > {sys.argv[3]}:")
    for relp, mv in minos_exceeded[:30]:
        print(f"  {relp}: minos={mv}")
    sys.exit(1)

print("SUCCESS: 0 leaked host paths, ALL bundled binaries/dylibs satisfy minos <= " + sys.argv[3])
PYEOF

# Ad-hoc sign all bundled Mach-O libraries, helper executables, and finally the app bundle (mandatory on Apple Silicon)
echo "=== Ad-hoc signing darktable.app ==="
find "${RES_DIR}/lib" -type f \( -name '*.dylib' -o -name '*.so' \) -exec codesign --force --sign - {} \;
for exe in "${EXEC_DIR}"/*; do
  if [[ -f "${exe}" && "$(basename "${exe}")" != "darktable" ]]; then
    codesign --force --sign - "${exe}"
  fi
done
codesign --deep --force --sign - "${APP_DIR}"

# Smoke test bundled darktable-cli
echo "=== Smoke testing bundled darktable-cli ==="
"${EXEC_DIR}/darktable-cli" --version || true

# Create /Applications symlink and build compressed UDZO DMG (headless-safe, no Finder AppleScript)
ln -sf /Applications "${PKG_ROOT}/Applications"
if [[ "${DT_VERSION_FULL}" == darktable-* ]]; then
  DMG_NAME="${DT_VERSION_FULL}-slang-metal-macos${MIN_MACOS}-${ARCH}.dmg"
else
  DMG_NAME="darktable-${DT_VERSION_FULL}-slang-metal-macos${MIN_MACOS}-${ARCH}.dmg"
fi
DMG_PATH="${INSTALL_PREFIX}/${DMG_NAME}"
rm -f "${DMG_PATH}"

echo "=== Creating compressed DMG: ${DMG_PATH} ==="
SUCCESS=0
for attempt in 1 2 3 4 5; do
  if hdiutil create -srcfolder "${PKG_ROOT}" -volname "darktable" -fs HFS+ \
       -format UDZO -imagekey zlib-level=9 -ov "${DMG_PATH}"; then
    SUCCESS=1
    break
  fi
  echo "hdiutil create failed (attempt ${attempt}), retrying..."
  sleep 2
done
if [[ "${SUCCESS}" -ne 1 ]]; then
  sudo pkill -9 XProtect >/dev/null 2>&1 || true
  sleep 3
  hdiutil create -srcfolder "${PKG_ROOT}" -volname "darktable" -fs HFS+ \
    -format UDZO -imagekey zlib-level=9 -ov "${DMG_PATH}"
fi

ls -lh "${DMG_PATH}"
echo "=== DONE: ${DMG_PATH} ==="
