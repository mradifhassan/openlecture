#!/bin/sh
# Build a Debian/Ubuntu .deb from the current source tree.
#
#   ./packaging/build-deb.sh
#   VERSION=3.0.2 ./packaging/build-deb.sh
#
# Runtime dependencies are read from the linked libraries, so the package stays
# correct when a distro renames a library package (for example the t64
# transition).

set -eu
. "$(dirname -- "$0")/common.sh"

command -v dpkg-deb >/dev/null 2>&1 || {
    echo "error: dpkg-deb is required (install dpkg-dev)" >&2
    exit 1
}

ensure_package_build
make_outdir

stage=$(mktemp -d "${TMPDIR:-/tmp}/openlecture-deb.XXXXXX")
trap 'rm -rf "$stage"' EXIT INT TERM
stage_tree "$stage"

# Map each directly linked soname to the Debian package that owns it.
deps_file="$stage/.deps"
: > "$deps_file"
for lib in $(readelf -d "$BUILDDIR/openlecture" |
             sed -n 's/.*Shared library: \[\(.*\)\]/\1/p'); do
    path=$(ldd "$BUILDDIR/openlecture" |
           awk -v want="$lib" '$1 == want && $2 == "=>" { print $3 }')
    [ -n "$path" ] || continue
    owner=$(dpkg -S "$path" 2>/dev/null | head -n 1 | cut -d: -f1)
    [ -n "$owner" ] || continue
    printf '%s\n' "$owner" >> "$deps_file"
done
deps=$(sort -u "$deps_file" | paste -sd, - | sed 's/,/, /g')
rm -f "$deps_file"

mkdir -p "$stage/DEBIAN"
cat > "$stage/DEBIAN/control" <<EOF
Package: $PKG_NAME
Version: $VERSION
Section: video
Priority: optional
Architecture: $(dpkg --print-architecture)
Maintainer: $MAINTAINER
Installed-Size: $(size_kib "$stage")
Depends: $deps
Recommends: yt-dlp
Homepage: $PROJECT_URL
Description: Native GTK4 client for educational YouTube lectures
 Open Lecture plays lectures from the OnnoRokom, Alchemy, Logical Beliefs,
 and One Hour Classroom catalogs with a lightweight GTK4 interface.  It uses
 FFmpeg for playback, SDL2 for audio, and yt-dlp to resolve stream URLs.
EOF

# Keep the system icon cache useful even on desktops that do not run a
# per-user hicolor trigger.
cat > "$stage/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -q -t /usr/share/icons/hicolor || true
fi
if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database -q /usr/share/applications || true
fi
exit 0
EOF
cat > "$stage/DEBIAN/postrm" <<'EOF'
#!/bin/sh
set -e
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -q -t /usr/share/icons/hicolor || true
fi
exit 0
EOF
chmod 0755 "$stage/DEBIAN/postinst" "$stage/DEBIAN/postrm"

out="$OUTDIR/${PKG_NAME}_${VERSION}_$(dpkg --print-architecture).deb"
dpkg-deb --root-owner-group -Zxz --build "$stage" "$out" >/dev/null
echo "$out"
