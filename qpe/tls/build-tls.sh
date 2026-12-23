#!/bin/sh
# Build the TLS update for the vendor NP1501 userspace:
#
#   out/libssl.so.0.9.8, out/libcrypto.so.0.9.8
#       OpenSSL 1.0.2u (TLS 1.2) with the vendor soname, replacing the
#       vendor OpenSSL 0.9.8h (TLS 1.0 at most), which the vendor browser
#       (Konqueror/Embedded, KDE3 KSSL) dlopen()s by that name. 1.0.2 is
#       the last series that keeps the 0.9.8-era public structs KSSL's
#       compiled-in macros read (1.1+ made them opaque). The patch
#       (openssl-1.0.2u-noah-compat.patch, -DNOAH_COMPAT) maps KSSL's
#       fixed SSLv3/TLSv1 client methods to version-flexible TLS and adds
#       SNI from libnoah-sni.so.
#   out/libnoah-sni.so
#       getaddrinfo() wrapper that records host names for SNI (noah-sni.c),
#       preloaded into the QPE session.
#
# The libraries must run on the vendor glibc 2.3.6 (hard-float o32, MIPS I
# code, 4Kc-safe), so they are compiled with the R1 gcc 11 toolchain
# against a sysroot taken from the vendor rootfs image (headers, crt
# files, libc/libdl), not against the toolchain's own glibc 2.35.
# SysV hash only: the 2.3.6 dynamic linker predates DT_GNU_HASH.
#
# Usage: build-tls.sh     (output in kernel/qpe/tls/out; picked up by
#                          scripts/build-qpe-initramfs.sh)
# Env: TOOLCHAIN (R1 gcc 11 prefix dir), ROOTFS_IMG (vendor rootfs image),
#      WORK (scratch dir, default tmp/noah-tls in the workspace)
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
WS=$(cd "$HERE/../../.." && pwd)
TOOLCHAIN=${TOOLCHAIN:-$HOME/qemu-user/mipsel-linux-11.2.0-8f6af9284450}
ROOTFS_IMG=${ROOTFS_IMG:-$WS/np1501/np1501-rootfs.img}
WORK=${WORK:-$WS/tmp/noah-tls}
OUT="$HERE/out"

OSSL=openssl-1.0.2u
OSSL_URL=https://www.openssl.org/source/old/1.0.2/$OSSL.tar.gz
OSSL_SHA256=ecd0c6ffb493dd06707d38b14bb4d8c2288bb7033735606569d8f90f89669d16

T=$TOOLCHAIN/bin/mipsel-linux-
[ -x "${T}gcc" ] || { echo "missing toolchain: ${T}gcc" >&2; exit 1; }
[ -f "$ROOTFS_IMG" ] || { echo "missing rootfs image: $ROOTFS_IMG" >&2; exit 1; }
command -v 7z >/dev/null || { echo "7z is needed to read $ROOTFS_IMG" >&2; exit 1; }
mkdir -p "$WORK" "$OUT"

# --- vendor sysroot (glibc 2.3.6) -----------------------------------------
SR=$WORK/sysroot
if [ ! -f "$SR/usr/include/stdio.h" ]; then
    rm -rf "$SR"
    mkdir -p "$SR"
    # 7z exits non-zero for the image's link-via-link entries it skips
    # (e.g. lib/libcap.so); check the files the build needs instead
    7z x -y -o"$SR" "$ROOTFS_IMG" 'lib/*' 'usr/lib/*.o' 'usr/lib/libc.so' \
        'usr/lib/libc_nonshared.a' 'usr/include/*' \
        -xr'!usr/include/openssl' >/dev/null 2>&1 || true
    for f in usr/include/stdio.h usr/lib/crti.o usr/lib/libc_nonshared.a \
             lib/libc.so.6 lib/libdl.so.2 lib/ld.so.1; do
        [ -e "$SR/$f" ] || { echo "sysroot: missing $f" >&2; exit 1; }
    done
    # the image's usr/lib/libdl.so is a relative link into /lib
    ln -sf ../../lib/libdl.so.2 "$SR/usr/lib/libdl.so"
fi

# gcc's limits.h needs its syslimits.h; the rest of include-fixed holds
# headers fixed up from the toolchain's glibc 2.35 and must not be used
GI=$TOOLCHAIN/lib/gcc/mipsel-linux/11.2.0
mkdir -p "$WORK/gccfix"
cp "$GI/include-fixed/limits.h" "$GI/include-fixed/syslimits.h" "$WORK/gccfix/"

VCC=$WORK/vcc
cat > "$VCC" <<EOF
#!/bin/sh
exec ${T}gcc -nostdinc -isystem $GI/include -isystem $WORK/gccfix \\
    -isystem $SR/usr/include -B$SR/usr/lib/ -L$SR/usr/lib -L$SR/lib \\
    -Wl,-rpath-link,$SR/lib:$SR/usr/lib \\
    -march=mips1 -mabi=32 -mhard-float -fgnu89-inline -fcommon \\
    -Wl,--hash-style=sysv -static-libgcc "\$@"
EOF
chmod +x "$VCC"

# --- OpenSSL --------------------------------------------------------------
TARBALL=$WORK/$OSSL.tar.gz
if [ ! -f "$TARBALL" ]; then
    curl -sSLf -o "$TARBALL.part" "$OSSL_URL"
    mv "$TARBALL.part" "$TARBALL"
fi
echo "$OSSL_SHA256  $TARBALL" | sha256sum -c --quiet

rm -rf "$WORK/$OSSL"
tar xzf "$TARBALL" -C "$WORK"
cd "$WORK/$OSSL"
patch -p1 -s < "$HERE/openssl-1.0.2u-noah-compat.patch"
# vendor soname: libssl.so.0.9.8 / libcrypto.so.0.9.8
sed -i 's/# define SHLIB_VERSION_NUMBER "1.0.0"/# define SHLIB_VERSION_NUMBER "0.9.8"/' \
    crypto/opensslv.h
./Configure linux-generic32 shared no-asm no-ssl2 no-zlib no-hw no-gost \
    -DNOAH_COMPAT --prefix=/usr --openssldir=/usr/lib/ssl >/dev/null
# the 1.0.2 build is not parallel-safe
MK="CC=$VCC RANLIB=${T}ranlib NM=${T}nm"
make $MK "AR=${T}ar r" depend >/dev/null 2>&1
make $MK "AR=${T}ar r" build_libs >"$WORK/openssl-build.log" 2>&1 ||
    { tail -20 "$WORK/openssl-build.log"; exit 1; }

# --- SNI helper -------------------------------------------------------------
"$VCC" -shared -fPIC -O2 -Wall -Wextra -o "$WORK/libnoah-sni.so" \
    "$HERE/noah-sni.c" -ldl

# --- install + checks ---------------------------------------------------------
for f in libssl.so.0.9.8 libcrypto.so.0.9.8; do
    ${T}strip --strip-unneeded -o "$OUT/$f" "$WORK/$OSSL/$f"
done
${T}strip --strip-unneeded -o "$OUT/libnoah-sni.so" "$WORK/libnoah-sni.so"

for f in "$OUT"/*.so*; do
    # 4Kc (MIPS32 R1) safety scan, PLAN.md decision 19
    # a failing objdump must stop the build, not count as "nothing found"
    # -m: objdump does not decode R2 opcodes in a file marked R1
    ${T}objdump -d -m mips:isa32r2 "$f" > "$WORK/lib.dis"
    r2=$(grep -cE '\b(ins|ext|dpop|wsbh|seb|seh|rotr|rotrv|ror|rorv)\b' "$WORK/lib.dis" || true)
    # symbol versions must exist in the vendor glibc 2.3.6
    vers=$(readelf -V "$f" | grep -o 'GLIBC_[0-9.]*' | sort -uV | tr '\n' ' ')
    case "$vers" in
    *GLIBC_2.[4-9]*|*GLIBC_2.[1-9][0-9]*)
        echo "REFUSING: $f needs $vers (vendor glibc is 2.3.6)" >&2; exit 1 ;;
    esac
    if [ "$r2" -ne 0 ]; then
        echo "REFUSING: $f has $r2 R2+ instructions" >&2; exit 1
    fi
    if readelf -d "$f" | grep -q GNU_HASH; then
        echo "REFUSING: $f has DT_GNU_HASH" >&2; exit 1
    fi
    echo "built: $f ($(stat -c %s "$f") bytes; $vers)"
done
