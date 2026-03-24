# xf86-video-illumosfb

Xorg DDX framebuffer driver for illumos UEFI GOP systems.

Provides an unaccelerated framebuffer driver for running a 2D X11 desktop
on illumos systems where no native GPU driver exists (e.g. Nvidia Blackwell,
recent AMD, Intel Arc). Works with any system that exposes a UEFI GOP
framebuffer via `/dev/fb0` through the kernel's `gfxp_bitmap` driver.

Based on [xf86-video-wsfb](https://gitlab.freedesktop.org/xorg/driver/xf86-video-wsfb)
(NetBSD) and [xf86-video-scfb](https://gitlab.freedesktop.org/xorg/driver/xf86-video-scfb)
(FreeBSD).

## Building

Prerequisites:
- GCC
- Xorg server development headers (`pkg-config xorg-server`)
- xorg-macros (`developer/build/autoconf/xorg-macros` on OpenIndiana)
- autoconf, automake, libtool

```
./autogen.sh
make
pfexec make install
```

## Configuration

Minimal `/etc/X11/xorg.conf`:

```
Section "Device"
    Identifier "Card0"
    Driver     "illumosfb"
EndSection

Section "Screen"
    Identifier "Screen0"
    Device     "Card0"
EndSection
```

## Limitations

- Resolution is fixed to whatever UEFI GOP set at boot time — no mode switching
- Software rendering only — no hardware acceleration
- TrueColor (32bpp XRGB8888) only

## License

ISC. See [LICENSE](LICENSE) for details.
