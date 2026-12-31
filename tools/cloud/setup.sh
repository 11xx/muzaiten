#!/bin/bash
# Install the pinned toolchain that tools/cloud/run uses: an Ubuntu 26.10 tree in
# a directory of its own. It needs no root, apt or container runtime. Every
# download is checked against its hash in packages.lock.
#
# To update, set a newer snapshot time below. Then run
# `tools/cloud/setup.sh --lock` on an Ubuntu machine.
set -euo pipefail
umask 022

suite=stonking
snapshot=https://snapshot.ubuntu.com/ubuntu/20261228T000000Z
# The snapshot keeps every pinned version. The archive drops superseded ones, so
# it is only the fallback for a machine that cannot reach the snapshot.
archive=http://archive.ubuntu.com/ubuntu
packages=(
    # The base system
    base-files base-passwd bash coreutils dash debianutils diffutils findutils gawk grep gzip
    hostname libc-bin login ncurses-base ncurses-bin perl procps sed tar util-linux xz-utils
    # Compilers and build tools
    g++-16 cmake ninja-build make mold ccache pkgconf git python3
    # Libraries from CMakeLists.txt and cmake/UmberStack.cmake
    libpng-dev libjpeg-dev zlib1g-dev libzstd-dev libwebp-dev libjxl-dev libtiff-dev libgif-dev
    libavformat-dev libavcodec-dev libavutil-dev libtag-dev libchromaprint-dev
    libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libpipewire-0.3-dev
    libglib2.0-dev libsystemd-dev libsecret-1-dev libsodium-dev libcurl4-openssl-dev
    libsqlite3-dev libutf8proc-dev libmimalloc-dev libjson-c-dev
    libsdl3-dev libfreetype-dev libharfbuzz-dev libfontconfig-dev libvulkan-dev libatspi2.0-dev
    # Programs and plugins that the checks run
    bubblewrap dbus-daemon xvfb xauth at-spi2-core gnome-keyring gpg gpg-agent gpgv strace xdotool openssl
    ffmpeg flac gstreamer1.0-tools gstreamer1.0-alsa gstreamer1.0-plugins-good gstreamer1.0-plugins-bad
    gstreamer1.0-libav pipewire pipewire-pulse wireplumber pulseaudio-utils
    mesa-vulkan-drivers python3-dbus python3-gi python3-numpy python3-xlib
    fonts-dejavu-core fonts-noto-core fonts-noto-mono fonts-noto-cjk fonts-noto-color-emoji
    makepkg
)

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
if [[ $(id -u) == 0 ]]; then default=/opt/muzaiten-toolchain; else default=$HOME/.cache/muzaiten-toolchain; fi
root=${MUZAITEN_TOOLCHAIN:-$default}
new=$root.new

fail() { printf 'setup.sh: %s\n' "$*" >&2; exit 1; }
# Fetch the files that a curl configuration on standard input names. One server
# sends each stream slowly, so many run at once.
download() { curl -fsSL --retry 5 --connect-timeout 20 --remote-name-all -Z --parallel-max 24 -K -; }
status() { curl -sS -o /dev/null --max-time 20 -w '%{http_code}' "$1/dists/$suite/InRelease" 2>&1 || true; }

# Resolve the package list against the signed index and record every hash.
lock() {
    local pocket options
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    mkdir -p "$tmp"/{lists/partial,cache/archives/partial,parts,debs}
    for pocket in "" -updates -security; do
        echo "deb [signed-by=/usr/share/keyrings/ubuntu-archive-keyring.gpg]" \
            "$snapshot $suite$pocket main universe"
    done > "$tmp/sources"
    : > "$tmp/status"
    options=(-qq -o "Dir::State=$tmp" -o "Dir::State::lists=$tmp/lists" -o "Dir::Cache=$tmp/cache"
        -o "Dir::State::status=$tmp/status" -o "Dir::Etc::sourcelist=$tmp/sources"
        -o "Dir::Etc::sourceparts=$tmp/parts" -o APT::Sandbox::User= -o APT::Install-Recommends=false
        -o Acquire::Languages=none -o Acquire::ForceHash=SHA512)
    apt-get "${options[@]}" update
    apt-get "${options[@]}" --print-uris install "${packages[@]}" > "$tmp/uris"
    # The 1.6.8 GStreamer sink can block the PipeWire loop during shutdown.
    # Resolve just the LTS plugin separately to keep the compiler and server
    # on the main snapshot. Both plugins use the libpipewire-0.3 ABI.
    echo "deb [signed-by=/usr/share/keyrings/ubuntu-archive-keyring.gpg]" \
        "$snapshot noble-updates main" > "$tmp/sources"
    apt-get "${options[@]}" -o Acquire::ForceHash=SHA256 update
    cd "$tmp/debs"
    apt-get "${options[@]}" --print-uris download gstreamer1.0-pipewire/noble-updates >> "$tmp/uris"
    sed -E "s/^'([^']+)'.*/url = \"\1\"/" "$tmp/uris" | download
    sed -E "s/^'[^']*\/([^'\/]+)' .* SHA512:([0-9a-f]+)$/\2  \1/" "$tmp/uris" | sha512sum -c --quiet -
    sed -E "s/^'[^']*\/ubuntu\/[^\/]+\/([^']+)' .*/\1/" "$tmp/uris" | LC_ALL=C sort | while read -r path; do
        echo "$(sha256sum < "${path##*/}" | cut -d' ' -f1)  $path"
    done > "$here/packages.lock"
}

works() { if "$@" > /dev/null 2>&1; then echo yes; else echo no; fi; }

report() {
    local host code
    # shellcheck source=/dev/null
    echo "System:     $(. /etc/os-release && echo "${PRETTY_NAME:-unknown}"), Linux $(uname -r), $(uname -m)"
    echo "Resources:  $(nproc) CPUs, $(awk '/MemTotal/ {t=$2} /MemAvailable/ {a=$2} END {printf "%.1f GiB memory, %.1f GiB available", t/1048576, a/1048576}' /proc/meminfo)"
    echo "Disk:       $(df -Ph "$parent" | awk 'END {print $4 " free on " $6}') for $root"
    echo "User:       $(id -un 2> /dev/null || echo unnamed) (uid $(id -u)), sudo without a password: $(works sudo -n true)"
    echo "Mounts:     as this user: $direct, in a user namespace: $userns, AppArmor restriction: $(cat /proc/sys/kernel/apparmor_restrict_unprivileged_userns 2> /dev/null || echo none)"
    for host in "$snapshot" "$archive"; do
        code=$(status "$host")
        [[ $code == 200 ]] && code=reachable || code="blocked ($code)"
        echo "Server:     $host $code"
    done
}

if [[ ${1:-} == --lock ]]; then lock; exit; fi
[[ $# == 0 ]] || fail 'usage: setup.sh [--lock]'
for tool in awk curl dpkg-deb sha256sum tar unshare; do
    command -v "$tool" > /dev/null || fail "this machine has no $tool"
done
parent=$(dirname "$root")
mkdir -p "$parent"
direct=$(works unshare --mount --pid --fork --mount-proc true)
userns=$(works unshare --map-root-user --mount --pid --fork --mount-proc true)
report
[[ $(uname -sm) == 'Linux x86_64' ]] || fail 'the toolchain is for Linux on x86_64'
[[ $direct$userns == *yes* ]] || fail 'this machine allows no private mounts. Use root with CAP_SYS_ADMIN, or allow' \
    'unprivileged user namespaces (on Ubuntu, sysctl kernel.apparmor_restrict_unprivileged_userns=0)'

# The stamp names the inputs, so changed inputs install a new tree.
stamp=$(cat "$here/setup.sh" "$here/packages.lock" | sha256sum)
if [[ -f $root/stamp && $(< "$root/stamp") == "$stamp" ]]; then
    echo "The toolchain in $root is current."
    exit 0
fi
# The finished tree replaces $root, so a directory chosen by mistake is left alone.
replaceable() {
    local listing
    [[ -e $root || -L $root ]] || return 0
    if [[ -f $root/stamp && $(< "$root/stamp") =~ ^[0-9a-f]{64}\ \ -$ ]]; then
        [[ -e $root/usr/bin/gcc-16 || -L $root/usr/bin/gcc ]]
        return
    fi
    [[ -d $root ]] && listing=$(ls -A "$root") && [[ -z $listing ]]
}
replaceable || fail "$root holds other files and is not a toolchain. Set MUZAITEN_TOOLCHAIN to a new directory"
(( $(df -Pk "$parent" | awk 'END {print $4}') > 4000000 )) || fail "$parent needs 4 GB of free space"

chmod -R u+w "$new" 2> /dev/null || true
rm -rf "$new"
mkdir -p "$new"/{tree/usr/{bin,sbin,lib,lib64},debs}
server=$snapshot
[[ $(status "$snapshot") == 200 ]] || server=$archive
echo "Downloading from $server."
cd "$new/debs"
sed "s|^[0-9a-f]*  \(.*\)|url = \"$server/\1\"|" "$here/packages.lock" | download
sed 's|  .*/|  |' "$here/packages.lock" | sha256sum -c --quiet -

echo 'Unpacking.'
for dir in bin sbin lib lib64; do ln -s "usr/$dir" "$new/tree/$dir"; done
unpack() {
    local deb
    for deb; do
        dpkg-deb --fsys-tarfile "$deb" \
            | tar -x -C "$new/tree" --no-same-owner --no-same-permissions --keep-directory-symlink \
                --exclude='./usr/share/doc/*' --exclude='./usr/share/man/*' --exclude='./usr/share/locale/*'
    done
}
export new; export -f unpack
printf '%s\0' ./*.deb | xargs -0 -n 24 -P "$(nproc)" bash -euo pipefail -c 'unpack "$@"' -

echo 'Configuring.'
tree=$new/tree lib=$new/tree/usr/lib/x86_64-linux-gnu
for tool in gcc g++ cpp gcc-ar gcc-nm gcc-ranlib; do ln -sf "$tool-16" "$tree/usr/bin/$tool"; done
ln -sf gcc "$tree/usr/bin/cc"
ln -sf g++ "$tree/usr/bin/c++"
ln -sf gawk "$tree/usr/bin/awk"
ln -sf python3 "$tree/usr/bin/python"
# The desktop looks for its fonts here first.
ln -s truetype/noto "$tree/usr/share/fonts/noto"
# The test network contains only the loopback interface.
printf '%s\n' '127.0.0.1 localhost' '::1 localhost' > "$tree/etc/hosts"
# Debian selects these libraries with update-alternatives during installation.
ln -s blas/libblas.so.3 "$lib/libblas.so.3"
ln -s lapack/liblapack.so.3 "$lib/liblapack.so.3"
cp "$tree/usr/share/base-passwd/passwd.master" "$tree/etc/passwd"
cp "$tree/usr/share/base-passwd/group.master" "$tree/etc/group"
# This is the part of the packages' install scripts that the build and checks need.
"$lib/ld-linux-x86-64.so.2" --library-path "$lib" "$tree/usr/bin/bwrap" \
    --bind "$tree" / --dev /dev --proc /proc --unshare-pid --clearenv --setenv PATH /usr/bin:/usr/sbin \
    bash -euc 'ldconfig
        glib-compile-schemas /usr/share/glib-2.0/schemas
        /usr/lib/x86_64-linux-gnu/glib-2.0/gio-querymodules /usr/lib/x86_64-linux-gnu/gio/modules
        python3 -m compileall -qq /usr/lib/python3* || true
        dbus-uuidgen --ensure=/etc/machine-id' \
    || fail 'the toolchain could not be configured with bwrap; its error is above'

echo "$stamp" > "$tree/stamp"
rm -rf "$root"
mv "$tree" "$root"
rm -rf "$new"
echo "The toolchain is ready in $root."
