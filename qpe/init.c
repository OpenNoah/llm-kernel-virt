/*
 * noah-qpe initramfs /init — boot the vendor QPE desktop directly.
 * (PLAN.md §5.6; product runs replace the vendor busybox-init chain
 * with this direct chain.)
 *
 *   kernel -> /init (this) -> /etc/noah-qpe-init (written to the rootfs
 *   overlay on EVERY launch, base image untouched) -> /bin/sh
 *   /etc/runOpie (vendor setup: Qt/QPE env, fixnpkill) -> qpe
 *
 * No busybox init, no inittab, no rcS, no respawn loops. This init does
 * the kernel-side setup once and execs the startup script; the script
 * finishes the vendor-side setup and execs QPE. The script lives on the
 * writable qcow2 overlay (rebuilt fresh per launch by
 * run-noah-virt.sh --fresh), so the base image is never modified.
 *
 * Steps:
 *   1. devtmpfs on /dev; console: /dev/ttyS0 (fallback /dev/console),
 *      dup'd onto 0/1/2 so the whole chain inherits the serial console
 *   2. /proc, /sys
 *   3. root device from /proc/cmdline (fallback /dev/vda), mounted rw
 *      on /mnt; on failure retry read-only with a loud warning (QPE
 *      needs a writable root for settings/scratch)
 *   4. bind-mount /dev /proc /sys into the tree
 *   5. write /mnt/etc/noah-qpe-init (mode 0755)
 *   6. chroot("/mnt"), chdir("/"), execve the script (#!/bin/sh)
 *
 * Fatal failures print a message to the console and pause forever
 * (visible on serial; QEMU stays inspectable).
 *
 * Build: R1-clean only (PLAN.md decision 19) — zig cc -mcpu=mips32
 * (musl static, scan-clean; the /opt mips1-libc toolchain's static libc
 * drags in dead cop1 code that trips the whole-binary scan). See
 * scripts/build-qpe-initramfs.sh.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>

/*
 * The startup script — written to the rootfs overlay at /etc/noah-qpe-init
 * on every launch. This IS the modified startup script: it replaces the
 * vendor chain (busybox init -> inittab -> rcS -> runOpie) with
 * "setup, then execute QPE directly".
 */
static const char noah_qpe_script[] =
	"#!/bin/sh\n"
	"#\n"
	"# noah-qpe startup script — written to the rootfs overlay by the\n"
	"# initramfs /init on EVERY launch (base image untouched; the\n"
	"# overlay is rebuilt fresh per launch by run-noah-virt.sh --fresh).\n"
	"#\n"
	"# Replaces the vendor boot chain (busybox init -> inittab -> rcS ->\n"
	"# runOpie): the kernel-side setup is already done by /init (proc,\n"
	"# sysfs, devtmpfs mounted; rootfs mounted rw and bind-mounted into\n"
	"# this tree). Finish the vendor-side setup, then exec QPE directly\n"
	"# — no busybox init, no inittab, no respawn loops.\n"
	"\n"
	"# HOME=/ exactly like the vendor boot chain (busybox getty shell on\n"
	"# serial): qpe keeps its registry and per-app settings under\n"
	"# $HOME/Settings — with HOME=/root those went to /root/Settings and\n"
	"# qpe never saw the factory /Settings/qpe.conf (FirstUse gate).\n"
	"export HOME=/\n"
	"export TERM=linux\n"
	"\n"
	"# vendor environment: tslib/alsa paths + LANG=zh_CN (GBK userspace),\n"
	"# exactly what the vendor login shell sourced\n"
	". /etc/profile\n"
	"\n"
	"# audio node shim: the vendor kernel exposed the I2S OSS device as\n"
	"# /dev/dsp0 (rcS: mknod c 14 3, then ln -s /dev/dsp0 /dev/dsp and\n"
	"# /dev/sound/dsp -> dsp0). Our stack uses mainline OSS emulation over\n"
	"# virtio-snd, which provides /dev/dsp directly; forward the vendor\n"
	"# names to it so every vendor audio component (madplayer, mixer,\n"
	"# turnon mp3) resolves whichever name it opens.\n"
	"mkdir -p /dev/sound 2>/dev/null\n"
	"[ -e /dev/sound/dsp ] || ln -s /dev/dsp /dev/sound/dsp\n"
	"[ -e /dev/dsp0 ] || ln -s /dev/dsp /dev/dsp0\n"
	"\n"
	"# scratch space (the vendor rcS mounted ramfs/tmpfs here)\n"
	"mkdir -p /tmp /dev/shm 2>/dev/null\n"
	"# bring-up debug: dump cores for the vendor sound-server child\n"
	"# (read the core offline from the rootfs overlay after shutdown)\n"
	"echo '/root/core.%e.%p' > /proc/sys/kernel/core_pattern 2>/dev/null\n"
	"ulimit -c unlimited 2>/dev/null\n"
	"\n"
	"# UsrDisk: the vendor session (qpe -> npdiskcheck) mounts\n"
	"# /dev/ssfdc1 with vfat codepage=936,iocharset=cp936 on /mnt/UsrDisk.\n"
	"# The rootfs ships the same user data as UTF-8-named directories\n"
	"# (ext4 hands raw bytes to the GBK vendor UI, which mangles them);\n"
	"# the vendor-faithful view is the attached FAT32 volume (vdb),\n"
	"# mounted with codepage=936 so on-disk names land as GBK. An empty\n"
	"# volume is seeded once from the rootfs copy, and a .seeded marker\n"
	"# records it. A vendor user disk image is left as it is.\n"
	"mkdir -p /tmp/ud\n"
	"mount -t vfat -o codepage=936,iocharset=cp936 /dev/vdb /tmp/ud 2>/dev/null\n"
	"if [ $? = 0 ]; then\n"
	"  set -- /tmp/ud/*\n"
	"  if [ ! -e /tmp/ud/.seeded ] && [ ! -e \"$1\" ]; then\n"
	"    cp -r /mnt/UsrDisk/. /tmp/ud/ 2>/dev/null\n"
	"    touch /tmp/ud/.seeded\n"
	"    sync\n"
	"  fi\n"
	"  umount /tmp/ud\n"
	"fi\n"
	"[ -e /dev/ssfdc1 ] || ln -s /dev/vdb /dev/ssfdc1\n"
	"# The vendor turnon display (NMTurnonDisplay, libnmturnon) reads its\n"
	"# music/pictures from $OPIEDIR/data/system/turnon/... — on the real\n"
	"# device /opt/QtPalmtop/data is the data volume. Our flattened\n"
	"# rootfs lacks the link, so the boot animation silently skips;\n"
	"# link it to /mnt/Data where the assets live.\n"
	"[ -e /opt/QtPalmtop/data ] || ln -s /mnt/Data /opt/QtPalmtop/data\n"
	"\n"
	"# Network: with a virtio-net NIC attached (eth0, e.g. QEMU user\n"
	"# networking), lease an address the way the vendor network app\n"
	"# does for eth0 - udhcpc with /etc/udhcpc.script, which sets the\n"
	"# address, the default route and /etc/resolv.conf (the shipped one\n"
	"# names a vendor-era DNS server) - so the browser works from boot.\n"
	"# In the background: boot does not wait for the lease.\n"
	"if [ -e /sys/class/net/eth0 ]; then\n"
	"  ifconfig eth0 up\n"
	"  udhcpc --now --quit --interface=eth0 --script=/etc/udhcpc.script \\\n"
	"    >/dev/null 2>&1 &\n"
	"fi\n"
	"\n"
	"# The touch stack reads /Settings/pointercal and applies it to the\n"
	"# raw touch coordinates. Our jz-ts coords are already in panel space,\n"
	"# so a vendor calibration matrix would distort them; write a unity\n"
	"# (identity) matrix instead.\n"
	"#\n"
	"# Format: the vendor libqte's TPanel handler (QNP1000TPanelHandler-\n"
	"# Private -> QCalibratedMouseHandler::readCalibration) reads NINE\n"
	"# whitespace-separated ints from /mnt/ProgFS/QtPalmtop/Settings/\n"
	"# pointercal: a b c d e f <divisor> <offx> <offy>; transform() then\n"
	"# does (a*x+b*y+c)/divisor-offx, (d*x+e*y+f)/divisor-offy. With\n"
	"# fewer values the divisor stays 0 and the first touch divides by\n"
	"# zero (qpe SIGFPE; PID 1 -> kernel panic). /mnt/ProgFS/QtPalmtop/\n"
	"# Settings is a symlink to /Settings, so one seed covers both the\n"
	"# handler's path and runOpie's [ -f /Settings/pointercal ] gate.\n"
	"# Identity: a=1, e=1, divisor=1, offsets 0 (panel pixels 1:1).\n"
	"if [ -d /Settings ] && [ ! -e /Settings/pointercal ]; then\n"
	"  echo '1 0 0 0 1 0 1 0 0' > /Settings/pointercal\n"
	"fi\n"
	"\n"
	"# tslib (Qt TPanel -> QTSLibHandlerPrivate) reads the evdev\n"
	"# touchscreen but only emits once a calibration exists; ship a\n"
	"# default 16.16 affine mapping our 0..4095 abs range onto the\n"
	"# 320x240 panel so the absolute touch path works out of the box.\n"
	"if [ ! -e /etc/pointercal ]; then\n"
	"  echo '5104 0 0 0 3824 0' > /etc/pointercal\n"
	"fi\n"
	"\n"
	"# Factory-provisioned registry key: the vendor Settings volume\n"
	"# ships qpe.conf with [Startup] FirstUse = 0 (first-use done,\n"
	"# touch calibrated). Our flattened rootfs does not carry that\n"
	"# volume; without the key qpe runs the FirstUse calibration\n"
	"# wizard (blue 点击任意位置将继续 screen) on every boot instead\n"
	"# of the normal startup/turnon flow. Seed it when missing.\n"
	"if [ -d /Settings ]; then echo \"SEED: /Settings exists\"; else echo \"SEED: no /Settings\"; fi\n"
	"# NOTE: the vendor rootfs' /bin/grep is a toy that always exits 0\n"
	"# (even for no match / missing file), so do not trust grep exit\n"
	"# statuses here — match with case instead.\n"
	"case \"$(cat /Settings/qpe.conf 2>/dev/null)\" in\n"
	"*FirstUse*) echo \"SEED: key present\";;\n"
	"*)\n"
	"  printf '[Startup]\\nFirstUse = 0\\n' >> /Settings/qpe.conf\n"
	"  echo \"SEED: appended\"\n"
	"  ;;\n"
	"esac\n"
	"head -2 /Settings/qpe.conf 2>/dev/null\n"
	"\n"
	"# Factory defaults. The FirstUse wizard we skip above is also what\n"
	"# applies them: its constructor (qpe FirstUse::FirstUse) writes the\n"
	"# keys below every time it runs, and writes TurnonSetting [Setting]\n"
	"# TYPE = 0 when TYPE is missing - TYPE is the \"factory defaults applied\"\n"
	"# marker. Without them libnmturnon fell back to TYPE 4, the 20 s\n"
	"# carton (bg.mp3 on endless repeat, the jingle heard ~3 times), and\n"
	"# the volume/date/tts/brightness defaults were never set. Apply the\n"
	"# same set once, when TYPE is missing; other keys in the files are\n"
	"# kept. (The constructor also resets the clock to a default date when\n"
	"# it is invalid; our RTC follows the host, so that part is skipped.)\n"
	"ini_set() {\n"
	"  [ -f \"$1\" ] || : > \"$1\"\n"
	"  awk -v g=\"[$2]\" -v k=\"$3\" -v v=\"$4\" '\n"
	"    /^\\[/ { if (ing && !done) { print k \" = \" v; done = 1 }\n"
	"            ing = ($0 == g); print; next }\n"
	"    { if (ing && !done) { kk = $0; sub(/[ \\t]*=.*/, \"\", kk)\n"
	"        if (kk == k) { print k \" = \" v; done = 1; next } }\n"
	"      print }\n"
	"    END { if (!done) { if (!ing) print g; print k \" = \" v } }' \"$1\" > \"$1.new\" &&\n"
	"  mv \"$1.new\" \"$1\"\n"
	"}\n"
	"case \"$(cat /Settings/TurnonSetting.conf 2>/dev/null)\" in\n"
	"*TYPE*) ;;\n"
	"*)\n"
	"  ini_set /Settings/qpe.conf Volume VolumePercent 60\n"
	"  ini_set /Settings/qpe.conf Time AMPM 0\n"
	"  ini_set /Settings/qpe.conf Time MONDAY 1\n"
	"  ini_set /Settings/qpe.conf Date Separator /\n"
	"  ini_set /Settings/qpe.conf Date ShortOrder 273\n"
	"  ini_set /Settings/qpe.conf Date LongOrder 273\n"
	"  ini_set /Settings/qpe.conf Date ClockApplet 0\n"
	"  ini_set /Settings/locale.conf Location Timezone America/New_York\n"
	"  ini_set /Settings/tts.conf config Volume 19660\n"
	"  ini_set /Settings/tts.conf config VoiceSpeed 5\n"
	"  ini_set /Settings/tts.conf config VoiceTone 0\n"
	"  ini_set /Settings/tts.conf config Language 1\n"
	"  ini_set /Settings/tts.conf config Role 0\n"
	"  ini_set /Settings/apm.conf Battery Brightness 30\n"
	"  ini_set /Settings/apm.conf AC Brightness 30\n"
	"  ini_set /Settings/TurnonSetting.conf Setting TYPE 0\n"
	"  echo \"SEED: factory defaults applied\"\n"
	"  ;;\n"
	"esac\n"
	"\n"

	"\n"
	"# runOpie auto-detects the mouse by grepping usbfs (/proc/bus/usb/\n"
	"# devices). The emulated TPanel touch path does not currently drive\n"
	"# the cursor, so the USB mice path is the one that works; pin the\n"
	"# mouse env to TPanel-first with the mice fallback kept, exactly as\n"
	"# the working configuration had it. The patched copy of runOpie\n"
	"# lives on the overlay; the base image is untouched.\n"
	"# debug shell: only when noah_debugsh is on the kernel cmdline.\n"
	"# This boot chain has no getty (direct /init -> runOpie -> qpe),\n"
	"# so the serial has no shell by default; this hook gives one for\n"
	"# poking at a running desktop (app launches, env, mounts).\n"
	"# (same broken-grep note as above: match /proc/cmdline with case)\n"
	"case \"$(cat /proc/cmdline 2>/dev/null)\" in\n"
	"  *noah_debugsh*) /bin/sh -i </dev/ttyS0 >/dev/ttyS0 2>&1 &;;\n"
	"esac\n"
	"\n"
	"# QWS_MOUSE_PROTO pin: TPanel (the vendor jz-ts touch handler) only,\n"
	"# exactly like the vendor runOpie's touch branch. The cursor is the\n"
	"# kernel fbcon cursor during boot (CONFIG_FRAMEBUFFER_CONSOLE +\n"
	"# console=tty0); at runtime the vendor hides it (calibrated handler)\n"
	"# and pointing is by touch.\n"
	"# runOpie adds the USB mouse because the kernel lists one (the tablet);\n"
	"# used together with TPanel, it moves the pointer a second time. The\n"
	"# NP6800+ writes the line with double quotes.\n"
	"# The NP6800 has a mouse cursor and ships with relative USB mice; use\n"
	"# the absolute pointer feed of /init there (see mouse_feed()).\n"
	"sed -e \"s|QWS_MOUSE_PROTO=[\\\"']USB:/dev/input/mice TPanel:/dev/jz_ts[\\\"']|QWS_MOUSE_PROTO='TPanel:/dev/jz_ts'|\" -e \"s|QWS_MOUSE_PROTO=TPanel:/dev/jz_ts|QWS_MOUSE_PROTO='TPanel:/dev/jz_ts'|\" "
	"-e \"s|QWS_MOUSE_PROTO='USB:/dev/input/mice Microsoft:/dev/ttyS2'|QWS_MOUSE_PROTO='QVFbMouse:/dev/noah-mouse'|\" /etc/runOpie > /tmp/runOpie.noah 2>/dev/null && mv /tmp/runOpie.noah /etc/runOpie\n"
	"# NOTE: /opt/QtPalmtop/bin/audio is NOT a headless sound server —\n"
	"# it is the vendor 诺亚音乐 (Noah Music) player app (its /proc/<pid>/exe\n"
	"# and the relaunch-on-close behaviour prove it; the full sim's\n"
	"# resident 'audio' child is the same binary, spawned by qpe there).\n"
	"# An earlier init spawned+supervised it believing it a service:\n"
	"# that put a music window at boot, relaunched it after every close,\n"
	"# and made it race the turnon jingle for the exclusive dsp (the\n"
	"# jingle-loop symptom). Do not spawn it here; the player is a user\n"
	"# app, and idle click ticks play through librecorder's own dsp open.\n"
	"# TLS SNI helper (bound over /usr/lib/libnoah-sni.so by /init with\n"
	"# the OpenSSL 1.0.2u update): records the host names getaddrinfo()\n"
	"# resolves so the TLS library can send SNI, which the vendor\n"
	"# browser never sets. Session-wide; it only wraps getaddrinfo().\n"
	"# runOpie sets LD_PRELOAD itself (preloadable_libiconv), so append\n"
	"# $NOAH_PRELOAD there (the edit matches only the vendor line).\n"
	"# -s: an empty placeholder means the bind did not happen.\n"
	"if [ -s /usr/lib/libnoah-sni.so ]; then\n"
	"  export NOAH_PRELOAD=/usr/lib/libnoah-sni.so\n"
	"fi\n"
	"sed -e 's|^export LD_PRELOAD=$OPIEDIR/lib/preloadable_libiconv.so$|export LD_PRELOAD=\"$OPIEDIR/lib/preloadable_libiconv.so${NOAH_PRELOAD:+ $NOAH_PRELOAD}\"|' /etc/runOpie > /tmp/runOpie.noah 2>/dev/null && mv /tmp/runOpie.noah /etc/runOpie\n"
	"# vendor QPE setup + launch: Qt/QPE env, fixnpkill, $OPIEDIR/bin/qpe.\n"
	"# runOpie has no shebang — invoke the interpreter explicitly.\n"
	"exec /bin/sh /etc/runOpie\n";

static int console_fd = -1;

static void klog(const char *s)
{
	size_t n = strlen(s);

	if (console_fd >= 0)
		write(console_fd, s, n);
}

static void die(const char *what)
{
	char buf[256];
	int n;

	n = snprintf(buf, sizeof(buf), "NOAH-INIT: FATAL: %s: %s\n",
		     what, strerror(errno));
	if (console_fd >= 0)
		write(console_fd, buf, n);
	else if (n > 0)
		write(2, buf, n);
	for (;;)
		pause();
}

/*
 * Absolute pointer for the NP6800 desktop (not the NP6800+). It is made for
 * a mouse: it shows a cursor and highlights what is under it. Its USB mouse
 * handler only adds up relative motion, and the cursor ended up away from
 * the host pointer when that moved during boot. The touch handler of the
 * other models is absolute, but hides the cursor and ignores a pointer
 * without a button.
 *
 * libqte's QVFbMouse handler (made for Qt's virtual framebuffer) has both:
 * it reads { int x, y, buttons } records from the device it is given. Feed
 * it the USB tablet through a FIFO.
 */
#define MOUSE_FIFO	"/dev/noah-mouse"
#define MOUSE_BACKLOG	4	/* unread records before motion is held back */

/* the kernel's layout: musl's struct timeval is 64-bit */
struct evdev_event {
	unsigned long sec, usec;
	unsigned short type, code;
	int value;
};

struct qvfb_mouse {
	int x, y, buttons;
};

static int open_tablet(void)
{
	char path[32], name[80];
	int i, fd;

	for (;;) {
		for (i = 0; i < 16; i++) {
			snprintf(path, sizeof(path), "/dev/input/event%d", i);
			fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
			if (fd < 0)
				continue;
			memset(name, 0, sizeof(name));
			if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) > 0 &&
			    strstr(name, "Tablet"))
				return fd;
			close(fd);
		}
		usleep(200 * 1000);
	}
}

static int tablet_pos(int fd, int axis, int size)
{
	struct input_absinfo ai;
	int pos;

	if (ioctl(fd, EVIOCGABS(axis), &ai) < 0 || ai.maximum <= 0)
		return size / 2;
	pos = (ai.value * size + ai.maximum / 2) / ai.maximum;
	return pos < 0 ? 0 : pos >= size ? size - 1 : pos;
}

static void tablet_state(int fd, int w, int h, struct qvfb_mouse *m)
{
	unsigned char keys[KEY_MAX / 8 + 1];

	memset(keys, 0, sizeof(keys));
	ioctl(fd, EVIOCGKEY(sizeof(keys)), keys);
#define IS_DOWN(k)	(keys[(k) / 8] >> ((k) % 8) & 1)
	/* Qt: LeftButton 1, RightButton 2, MidButton 4 */
	m->buttons = IS_DOWN(BTN_LEFT) | IS_DOWN(BTN_RIGHT) << 1 |
		     IS_DOWN(BTN_MIDDLE) << 2;
	m->x = tablet_pos(fd, ABS_X, w);
	m->y = tablet_pos(fd, ABS_Y, h);
}

static void mouse_feed(void)
{
	struct fb_var_screeninfo vi;
	struct qvfb_mouse cur, sent = { -1, -1, 0 };
	struct evdev_event ev;
	struct pollfd pfd;
	int out, fd, w = 800, h = 480;

	/*
	 * Sleep until Qt opens the FIFO: the NP6800+ has the same machine
	 * type, but uses its touch screen. Then O_RDWR, so that writing does
	 * not depend on Qt keeping it open.
	 */
	fd = open(MOUSE_FIFO, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		_exit(1);
	out = open(MOUSE_FIFO, O_RDWR | O_CLOEXEC);
	if (out < 0)
		_exit(1);
	close(fd);
	fd = open("/dev/fb0", O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		if (ioctl(fd, FBIOGET_VSCREENINFO, &vi) == 0) {
			w = vi.xres;
			h = vi.yres;
		}
		close(fd);
	}

	pfd.fd = open_tablet();
	pfd.events = POLLIN;
	tablet_state(pfd.fd, w, h, &cur);
	for (;;) {
		int queued = 0, held = 0, i, n;

		if (cur.x != sent.x || cur.y != sent.y ||
		    cur.buttons != sent.buttons) {
			/*
			 * While Qt is busy, keep only the latest position:
			 * the cursor must not replay old motion afterwards.
			 * Button changes always go out.
			 */
			ioctl(out, FIONREAD, &queued);
			held = cur.buttons == sent.buttons &&
			       queued >= MOUSE_BACKLOG * (int)sizeof(cur);
			if (!held) {
				if (write(out, &cur, sizeof(cur)) < 0)
					_exit(1);
				sent = cur;
			}
		}

		if (poll(&pfd, 1, held ? 10 : -1) <= 0)
			continue;
		n = read(pfd.fd, &ev, sizeof(ev));
		if (n < 0 && errno != EAGAIN && errno != EINTR) {
			close(pfd.fd);
			pfd.fd = open_tablet();
			tablet_state(pfd.fd, w, h, &cur);
			continue;
		}
		/* up to the end of one report, so no click is merged away */
		while (n > 0) {
			if (ev.type == EV_SYN)
				break;
			i = ev.code == BTN_LEFT ? 1 :
			    ev.code == BTN_RIGHT ? 2 :
			    ev.code == BTN_MIDDLE ? 4 : 0;
			if (ev.type == EV_KEY && i)
				cur.buttons = ev.value ? cur.buttons | i :
							    cur.buttons & ~i;
			n = read(pfd.fd, &ev, sizeof(ev));
		}
		if (n > 0 && ev.code == SYN_DROPPED) {
			tablet_state(pfd.fd, w, h, &cur);
		} else {
			cur.x = tablet_pos(pfd.fd, ABS_X, w);
			cur.y = tablet_pos(pfd.fd, ABS_Y, h);
		}
	}
}

/*
 * NP2150 volume keys. The vendor keypad driver reports KEY_SCALE for + and
 * KEY_KPCOMMA for -, which the USB keyboards of the machine cannot send (the
 * first has no HID usage, the second none that QEMU produces). Change the
 * kernel's keymap of both keyboards, so that F12 is + and F11 is -; the
 * device has neither key. In the background: the USB devices may still be
 * on their way, and libqte does not care when it changes.
 */
#define HID_KEY_F11	0x70044
#define HID_KEY_F12	0x70045

static void map_volume_keys(void)
{
	static const unsigned int map[][2] = {
		{ HID_KEY_F11, KEY_KPCOMMA },
		{ HID_KEY_F12, KEY_SCALE },
	};
	char path[32], name[80];
	unsigned int done = 0;
	int i, fd, tries, found = 0;

	for (tries = 0; tries < 150 && found < 2; tries++) {
		for (i = 0; i < 16; i++) {
			if (done & 1u << i)
				continue;
			snprintf(path, sizeof(path), "/dev/input/event%d", i);
			fd = open(path, O_RDWR | O_CLOEXEC);
			if (fd < 0)
				continue;
			memset(name, 0, sizeof(name));
			if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) > 0 &&
			    strstr(name, "Keyboard")) {
				if (ioctl(fd, EVIOCSKEYCODE, map[0]) < 0 ||
				    ioctl(fd, EVIOCSKEYCODE, map[1]) < 0)
					klog("NOAH-INIT: WARNING: no volume keys\n");
				done |= 1u << i;
				found++;
			}
			close(fd);
		}
		if (found < 2)
			usleep(200 * 1000);
	}
	_exit(0);
}

static int machine_is(const char *model)
{
	char compat[128];
	int fd, n;

	fd = open("/proc/device-tree/compatible", O_RDONLY);
	if (fd < 0)
		return 0;
	n = read(fd, compat, sizeof(compat) - 1);
	close(fd);
	if (n <= 0)
		return 0;
	compat[n] = '\0';
	return strstr(compat, model) != NULL;
}

static void start_mouse_feed(void)
{
	if (!machine_is("np6800"))
		return;

	if (mkfifo(MOUSE_FIFO, 0600) < 0 && errno != EEXIST) {
		klog("NOAH-INIT: WARNING: no " MOUSE_FIFO ", no pointer\n");
		return;
	}
	if (fork() == 0)
		mouse_feed();
	klog("NOAH-INIT: " MOUSE_FIFO " is ready\n");
}

int main(void)
{
	const char *rootdev_fallback = "/dev/vda";
	char cmdline[1024];
	char rootdev[128];
	char msg[256];
	int fd, n, i;
	ssize_t w;
	char *argv[] = { "/etc/noah-qpe-init", NULL };
	char *envp[] = {
		"PATH=/bin:/sbin:/usr/bin:/usr/sbin",
		"HOME=/",
		"TERM=linux",
		NULL
	};

	/* 1) devtmpfs, then the serial console as our + inherited stdio */
	mkdir("/dev", 0755);
	if (mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) < 0)
		die("devtmpfs mount");
	fd = open("/dev/ttyS0", O_RDWR);
	if (fd < 0)
		fd = open("/dev/console", O_RDWR);
	if (fd >= 0) {
		console_fd = fd;
		dup2(fd, 0);
		dup2(fd, 1);
		dup2(fd, 2);
	}
	klog("NOAH-INIT: noah-qpe initramfs up (direct QPE boot)\n");

	/* 2) proc + sysfs */
	mkdir("/proc", 0755);
	if (mount("proc", "/proc", "proc", 0, NULL) < 0)
		die("proc mount");
	mkdir("/sys", 0755);
	if (mount("sysfs", "/sys", "sysfs", 0, NULL) < 0)
		die("sysfs mount");
	/* vendor Qt's TPanel path opens /dev/jz_ts; the noah-jzts driver
	 * registers the misc device as "jz-ts" */
	symlink("/dev/jz-ts", "/dev/jz_ts");
	/*
	 * JZ4750 (NP6800+): the vendor driver of /dev/tcsm only switches the
	 * program that opens it to kernel mode, for access to the TCSM and
	 * some privileged instructions. QEMU allows these in user mode where
	 * it has this node, so any file that can be opened will do.
	 */
	if (access("/proc/device-tree/soc/tcsm@f4000000", F_OK) == 0)
		symlink("/dev/null", "/dev/tcsm");
	start_mouse_feed();
	if (machine_is("np2150") && fork() == 0)
		map_volume_keys();

	/* 3) root device: root= from the cmdline, fallback vda */
	rootdev[0] = '\0';
	fd = open("/proc/cmdline", O_RDONLY);
	if (fd >= 0) {
		n = read(fd, cmdline, sizeof(cmdline) - 1);
		close(fd);
		if (n > 0) {
			cmdline[n] = '\0';
			{
				char *p = strstr(cmdline, "root=");

				if (p) {
					p += 5;
					for (i = 0; p[i] && p[i] != ' ' &&
						     i < (int)sizeof(rootdev) - 1; i++)
						rootdev[i] = p[i];
					rootdev[i] = '\0';
				}
			}
		}
	}
	if (rootdev[0] == '\0')
		strcpy(rootdev, rootdev_fallback);

	mkdir("/mnt", 0755);
	if (mount(rootdev, "/mnt", "ext4", 0, NULL) < 0) {
		int e = errno;

		n = snprintf(msg, sizeof(msg),
			     "NOAH-INIT: WARNING: %s rw mount failed (%s), retrying ro\n",
			     rootdev, strerror(e));
		klog(msg);
		if (mount(rootdev, "/mnt", "ext4", MS_RDONLY, NULL) < 0)
			die("root mount (rw and ro)");
		klog("NOAH-INIT: WARNING: root mounted READ-ONLY — QPE writes will fail\n");
	} else {
		klog("NOAH-INIT: root mounted rw on /mnt\n");
	}

	/* 4) bind-mount the pseudo file systems into the tree */
	mkdir("/mnt/dev", 0755);
	mkdir("/mnt/proc", 0755);
	mkdir("/mnt/sys", 0755);
	if (mount("/dev", "/mnt/dev", NULL, MS_BIND, NULL) < 0)
		die("bind /dev");
	/* MS_REC: carry the synthesized /proc/bus submounts (usbfs view) */
	if (mount("/proc", "/mnt/proc", NULL, MS_BIND | MS_REC, NULL) < 0)
		die("bind /proc");
	if (mount("/sys", "/mnt/sys", NULL, MS_BIND, NULL) < 0)
		die("bind /sys");

	/* 5) write the startup script to the (writable) overlay */
	fd = open("/mnt/etc/noah-qpe-init", O_WRONLY | O_CREAT | O_TRUNC, 0755);
	if (fd < 0)
		die("create /etc/noah-qpe-init");
	w = write(fd, noah_qpe_script, strlen(noah_qpe_script));
	close(fd);
	if (w != (ssize_t)strlen(noah_qpe_script))
		die("write /etc/noah-qpe-init");
	sync();
	n = snprintf(msg, sizeof(msg),
		     "NOAH-INIT: wrote /etc/noah-qpe-init (%zd bytes)\n",
		     strlen(noah_qpe_script));
	klog(msg);

	/* 5b) Overlay seed copy (base image untouched): the fatal-signal
	 * catcher, for future bring-up crashes. NOT preloaded by default
	 * (runOpie's LD_PRELOAD sed was removed once the qpe touch
	 * "crash" turned out to be the missing 9-int pointercal); re-add
	 * the sed to re-enable. NOTE: a one-instruction libqte patch used
	 * to be seeded here too ("dead sample-counter gate" in the NP1000
	 * handler); it was experimentally UNNECESSARY — the unpatched
	 * vendor libqte works on this stack — and has been removed. */
	{
		static const struct {
			const char *src;
			const char *dst;
			const char *tag;
		} copies[] = {
			{ "/usr/lib/libfpecatch.so",
			  "/mnt/usr/lib/libfpecatch.so", "fpecatch" },
		};
		unsigned ci;

		for (ci = 0; ci < sizeof(copies) / sizeof(copies[0]); ci++) {
			int in, out;
			char blk[8192];
			ssize_t r;
			ssize_t tot = 0;

			in = open(copies[ci].src, O_RDONLY);
			if (in < 0)
				continue;
			out = open(copies[ci].dst, O_WRONLY | O_CREAT |
				   O_TRUNC, 0644);
			if (out < 0) {
				close(in);
				continue;
			}
			while ((r = read(in, blk, sizeof(blk))) > 0) {
				if (write(out, blk, (size_t)r) != r)
					break;
				tot += r;
			}
			close(in);
			close(out);
			n = snprintf(msg, sizeof(msg),
				     "NOAH-INIT: %s: seeded %zd bytes\n",
				     copies[ci].tag, tot);
			klog(msg);
		}
	}

	/* 5c) TLS update (kernel/qpe/tls, carried in this initramfs under
	 * /noah/tls): bind OpenSSL 1.0.2u over the vendor 0.9.8h libraries
	 * that the vendor browser (Konqueror/Embedded) dlopen()s, and
	 * provide the SNI helper preloaded by the startup script. Bind
	 * mounts keep the vendor files on the base image and the overlay
	 * as they are; without the files nothing changes. The helper needs
	 * an (empty) placeholder on the overlay to bind onto. */
	{
		static const char *const libs[] = {
			"libssl.so.0.9.8", "libcrypto.so.0.9.8",
			"libnoah-sni.so",
		};
		unsigned li;

		for (li = 0; li < sizeof(libs) / sizeof(libs[0]); li++) {
			char src[64], dst[64];
			struct stat st;

			snprintf(src, sizeof(src), "/noah/tls/%s", libs[li]);
			snprintf(dst, sizeof(dst), "/mnt/usr/lib/%s", libs[li]);
			if (stat(src, &st) < 0)
				continue;
			if (stat(dst, &st) < 0) {
				fd = open(dst, O_WRONLY | O_CREAT, 0644);
				if (fd >= 0)
					close(fd);
			}
			n = snprintf(msg, sizeof(msg), "NOAH-INIT: tls: %s %s\n",
				     libs[li],
				     mount(src, dst, NULL, MS_BIND, NULL) < 0 ?
				     "bind failed" : "bound");
			klog(msg);
		}
	}

	/* 6) chroot into the vendor tree and exec the startup script */
	if (chroot("/mnt") < 0)
		die("chroot");
	if (chdir("/") < 0)
		die("chdir");
	klog("NOAH-INIT: exec /etc/noah-qpe-init\n");
	execve("/etc/noah-qpe-init", argv, envp);
	die("execve /etc/noah-qpe-init");
	return 0;
}