#!/usr/bin/env bash
# Fail the build if fyplugin_foonic.so requires symbol versions or libraries newer
# than the supported baseline. The baseline is the Flatpak fooyin 0.16.0 runtime
# (org.kde.Platform 6.11), so the plugin keeps loading there and on older native
# distros (issue #4: GLIBCXX_3.4.35 in 0.8.2/0.8.3 broke the Flatpak load).
#
# Raise a ceiling only together with dropping that platform from support.
set -u

GLIBCXX_MAX=3.4.34
CXXABI_MAX=1.3.15
QT_MAX=6.11
GLIBC_MAX=2.38

plugin="${1:?usage: check-plugin-abi.sh <fyplugin_foonic.so>}"
status=0

check_max() {
    local label="$1" pattern="$2" strip="$3" ceiling="$4" found
    found=$(objdump -T "$plugin" | grep -oE "$pattern" | sed "s/^${strip}//" | sort -V | tail -n 1)
    if [ -z "$found" ]; then
        echo "$label: (none)"
        return
    fi
    echo "$label: max $found (ceiling $ceiling)"
    if [ "$(printf '%s\n%s\n' "$ceiling" "$found" | sort -V | tail -n 1)" != "$ceiling" ]; then
        echo "ERROR: $plugin requires $label $found > $ceiling; it would fail to load on the baseline platform." >&2
        status=1
    fi
}

check_max GLIBCXX 'GLIBCXX_[0-9]+(\.[0-9]+)*' 'GLIBCXX_' "$GLIBCXX_MAX"
check_max CXXABI 'CXXABI_[0-9]+(\.[0-9]+)*' 'CXXABI_' "$CXXABI_MAX"
check_max Qt_6 'Qt_6\.[0-9]+' 'Qt_' "$QT_MAX"
check_max GLIBC 'GLIBC_[0-9]+(\.[0-9]+)*' 'GLIBC_' "$GLIBC_MAX"

# Every NEEDED library must exist in the Flatpak KDE 6.11 runtime or the fooyin app.
while IFS= read -r lib; do
    case "$lib" in
        libfooyin_*|libQt6*|libstdc++.so.6|libm.so.6|libgcc_s.so.1|libc.so.6 \
        |libGLX.so.0|libOpenGL.so.0|libdl.so.2|libpthread.so.0|ld-linux-*.so.*)
            ;;
        *)
            echo "ERROR: $plugin needs $lib, which is not in the Flatpak KDE 6.11 runtime." >&2
            status=1
            ;;
    esac
done < <(readelf -d "$plugin" | sed -n 's/.*Shared library: \[\(.*\)\].*/\1/p')

exit "$status"
