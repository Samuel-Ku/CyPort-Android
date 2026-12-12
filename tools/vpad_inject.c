// vpad_inject: a tiny virtual Xbox-style gamepad for driving the game from the host over adb.
//
// The port's on-screen virtual pad only responds while it is faded in, and its buttons are hard to hit
// reliably with synthesized taps. This helper creates a real kernel gamepad (vendor/product of an Xbox 360
// pad) through /dev/uinput and reads line commands on stdin: a, b, x, y, lb, rb, lt, rt, start, back,
// l3, r3, up, down, left, right, stick lx ly rx ry (each -32768..32767), exit. Each button command is a
// press (down, 70 ms, up) with SYN reports; hat commands pulse ABS_HAT0X/Y. One process stays resident for
// the whole session so the game enumerates the pad once.
//
// Build (NDK clang, aarch64): see tools/vpad.py header. Runs as the shell user (in the uhid/input groups).

#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int dev = -1;

static int emit(int type, int code, int value) {
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.code = code;
    ev.value = value;
    return write(dev, &ev, sizeof(ev)) == (ssize_t)sizeof(ev) ? 0 : -1;
}

static int syn(void) { return emit(EV_SYN, SYN_REPORT, 0); }

static int press(int code) {
    if (emit(EV_KEY, code, 1) < 0 || syn() < 0) return -1;
    usleep(70 * 1000);
    if (emit(EV_KEY, code, 0) < 0) return -1;
    return syn();
}

static int hat(int x, int y) {
    if (emit(EV_ABS, ABS_HAT0X, x) < 0 || emit(EV_ABS, ABS_HAT0Y, y) < 0 || syn() < 0) return -1;
    usleep(70 * 1000);
    if (emit(EV_ABS, ABS_HAT0X, 0) < 0 || emit(EV_ABS, ABS_HAT0Y, 0) < 0) return -1;
    return syn();
}

static int stick(int code, int value) {
    if (emit(EV_ABS, code, value) < 0) return -1;
    return syn();
}

static int setup_pad(void) {
    dev = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (dev < 0) {
        fprintf(stderr, "open /dev/uinput: %s\n", strerror(errno));
        return -1;
    }
    const int buttons[] = {BTN_SOUTH, BTN_EAST, BTN_WEST, BTN_NORTH, BTN_TL, BTN_TR,
                           BTN_THUMBL, BTN_THUMBR, BTN_SELECT, BTN_START, BTN_MODE};
    if (ioctl(dev, UI_SET_EVBIT, EV_KEY) < 0 || ioctl(dev, UI_SET_EVBIT, EV_ABS) < 0) goto fail;
    for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); ++i) {
        if (ioctl(dev, UI_SET_KEYBIT, buttons[i]) < 0) goto fail;
    }
    const int axes[] = {ABS_HAT0X, ABS_HAT0Y, ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_Z, ABS_RZ};
    for (size_t i = 0; i < sizeof(axes) / sizeof(axes[0]); ++i) {
        if (ioctl(dev, UI_SET_ABSBIT, axes[i]) < 0) goto fail;
    }
    // Legacy uinput_user_dev with explicit absmin/absmax: UI_ABS_SETUP alone left the hat axes at a 0..0 range
    // on this kernel (values clamped to 0, D-pad silently dead). The legacy struct carries the ranges.
    struct uinput_user_dev udev;
    memset(&udev, 0, sizeof(udev));
    udev.id.bustype = BUS_USB;
    udev.id.vendor = 0x045e;
    udev.id.product = 0x028e;  // Xbox 360 controller
    udev.id.version = 0x110;
    strcpy(udev.name, "Xbox 360 Controller (vpad)");
    udev.absmin[ABS_HAT0X] = -1; udev.absmax[ABS_HAT0X] = 1;
    udev.absmin[ABS_HAT0Y] = -1; udev.absmax[ABS_HAT0Y] = 1;
    udev.absmin[ABS_X] = -32768; udev.absmax[ABS_X] = 32767;
    udev.absmin[ABS_Y] = -32768; udev.absmax[ABS_Y] = 32767;
    udev.absmin[ABS_RX] = -32768; udev.absmax[ABS_RX] = 32767;
    udev.absmin[ABS_RY] = -32768; udev.absmax[ABS_RY] = 32767;
    udev.absmin[ABS_Z] = 0; udev.absmax[ABS_Z] = 255;
    udev.absmin[ABS_RZ] = 0; udev.absmax[ABS_RZ] = 255;
    if (write(dev, &udev, sizeof(udev)) != (ssize_t)sizeof(udev)) goto fail;
    if (ioctl(dev, UI_DEV_CREATE) < 0) goto fail;
    return 0;
fail:
    fprintf(stderr, "uinput setup: %s\n", strerror(errno));
    close(dev);
    dev = -1;
    return -1;
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);
    if (setup_pad() < 0) return 1;
    puts("READY");
    char line[128];
    while (fgets(line, sizeof(line), stdin)) {
        char cmd[32] = {0};
        if (sscanf(line, "%31s", cmd) != 1) continue;
        int rc = 0;
        if (!strcmp(cmd, "a")) rc = press(BTN_SOUTH);
        else if (!strcmp(cmd, "b")) rc = press(BTN_EAST);
        else if (!strcmp(cmd, "x")) rc = press(BTN_WEST);
        else if (!strcmp(cmd, "y")) rc = press(BTN_NORTH);
        else if (!strcmp(cmd, "lb")) rc = press(BTN_TL);
        else if (!strcmp(cmd, "rb")) rc = press(BTN_TR);
        else if (!strcmp(cmd, "l3")) rc = press(BTN_THUMBL);
        else if (!strcmp(cmd, "r3")) rc = press(BTN_THUMBR);
        else if (!strcmp(cmd, "back")) rc = press(BTN_SELECT);
        else if (!strcmp(cmd, "start")) rc = press(BTN_START);
        else if (!strcmp(cmd, "mode")) rc = press(BTN_MODE);
        else if (!strcmp(cmd, "lt")) { rc = emit(EV_ABS, ABS_Z, 255) || syn(); usleep(70 * 1000); rc |= emit(EV_ABS, ABS_Z, 0) || syn(); }
        else if (!strcmp(cmd, "rt")) { rc = emit(EV_ABS, ABS_RZ, 255) || syn(); usleep(70 * 1000); rc |= emit(EV_ABS, ABS_RZ, 0) || syn(); }
        else if (!strcmp(cmd, "up")) rc = hat(0, -1);
        else if (!strcmp(cmd, "down")) rc = hat(0, 1);
        else if (!strcmp(cmd, "left")) rc = hat(-1, 0);
        else if (!strcmp(cmd, "right")) rc = hat(1, 0);
        else if (!strcmp(cmd, "stick")) {
            int lx, ly, rx, ry;
            if (sscanf(line, "%*s %d %d %d %d", &lx, &ly, &rx, &ry) == 4) {
                rc = stick(ABS_X, lx) || stick(ABS_Y, ly) || stick(ABS_RX, rx) || stick(ABS_RY, ry);
            } else rc = -1;
        } else if (!strcmp(cmd, "exit")) {
            break;
        } else {
            fprintf(stderr, "unknown command: %s\n", cmd);
            continue;
        }
        if (rc < 0) fprintf(stderr, "emit %s failed: %s\n", cmd, strerror(errno));
        else puts("OK");
    }
    if (dev >= 0) {
        ioctl(dev, UI_DEV_DESTROY);
        close(dev);
    }
    return 0;
}
