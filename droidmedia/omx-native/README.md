# Native OMX `droidmedia` backend

This directory contains the libhybris-native implementation of the `droidmedia`
C API that `gst-droid`'s `droidvdec` element uses.  It talks to the vendor HIDL
OMX service directly and does not need `libstagefright` or `libmedia` from the
Android system image.

## Why

The stock `droidmedia` uses Android's `libstagefright`/`libmedia` stack.  On this
port the Android 16 userspace is only used for vendor blobs, and that stack
either fails to initialise or aborts in the libhybris linker.  This backend uses
only the stable HIDL OMX interfaces that the 32-bit vendor codec service already
exposes.

Behaviour that matters on Android 16 / this kernel:

* `ashmem_create_region()` cannot open `/dev/ashmem`, so buffers use
  `memfd_create()` + `ftruncate()` and are mapped through `hidl_memory`.
* `droid_media_codec_queue()` receives timestamps in microseconds from
  `gstdroidvdec` and must not divide them by 1000.
* Output-port reconfiguration follows the order the MTK decoder requires:
  `PortDisable` → wait → free buffers → `getParameter` → `PortEnable` →
  register buffers → wait for `PortEnabled`.  Registering buffers before
  `PortEnable` leaves the port wedged and every later input buffer is dropped.
* No manual `RefBase::incStrong()` on the OMX observer; the `sp<>` copy in
  `allocateNode()` handles the reference.

## Requirements

* The `hwservicemanager` and `android-omx` services running (see the
  `xiaomi-redmi-9a-linux` repository overlay, `etc/init.d/`).
* A media process environment whose `HYBRIS_LD_LIBRARY_PATH` puts
  `/system/lib64` first: Android 16's `libgui.so` references
  `eglDestroySyncKHR`, which the vendor EGL does not provide.  Use
  `droid-media-run` from the overlay for this, so the validated PowerVR/Xorg
  ordering in `HYBRIS_LD_LIBRARY_PATH` is left alone.

## Build

```sh
./build.sh                     # produces ./libdroidmedia.so
OUT=/tmp/libdroidmedia.so ./build.sh
```

Debug frame capture (writes the first decoded frame to `/tmp/frame0.yuv`):

```sh
CXXFLAGS=-DDROIDMEDIA_DUMP_FRAME ./build.sh
```

## Install

The element loads the library from the normal dynamic loader path, and the
device keeps a second copy in `/usr/local/lib` that takes precedence:

```sh
install -m 755 libdroidmedia.so /usr/lib/libdroidmedia.so
install -m 755 libdroidmedia.so /usr/local/lib/libdroidmedia.so
```

## Verify

```sh
droid-media-run gst-launch-1.0 filesrc location=clip.mp4 ! qtdemux \
    ! h264parse ! droidvdec ! fakesink sync=false
```

A clean run reports `Delivering frame` for every frame and ends with
`Execution ended after ...`.
