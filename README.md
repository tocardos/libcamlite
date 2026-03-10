# libcamlite

this is a fork from libcamlite, modified to feed frigate with 2 h264 streams.

libcamlite is a C++ wrapper for creating h264 and lowres h264  video streams on a raspberry pi.




## Prerequisites
To build this library you will need to build libcamera and rpicam-apps.  We currently are building against the following versions:

rpicam-apps build: 1.9.1
libcamera build: v0.5.2+99-bfd68f78

Although it is best to follow their individual guides, here's a brief summary of what it takes:

### Build libcamera
Follow the instructions under "Getting Started" in the libcamera git page, roughly:

```
sudo apt install -y python-pip git python3-jinja2
sudo apt install -y libboost-dev
sudo apt install -y libgnutls28-dev openssl libtiff-dev pybind11-dev
sudo apt install -y qtbase5-dev libqt5core5a libqt5widgets
sudo apt install -y meson cmake
sudo apt install -y python3-yaml python3-ply
sudo apt install -y libglib2.0-dev libgstreamer-plugins-base1.0-dev
git clone https://github.com/raspberrypi/libcamera.git
cd libcamera
meson setup build --buildtype=release -Dpipelines=rpi/vc4,rpi/pisp -Dipas=rpi/vc4,rpi/pisp -Dv4l2=true -Dgstreamer=enabled -Dtest=false -Dlc-compliance=disabled -Dcam=disabled -Dqcam=disabled -Ddocumentation=disabled -Dpycamera=enabled
ninja -C build install
```

### Build rpicam-apps
Follow the instructions under https://www.raspberrypi.com/documentation/computers/camera_software.html#building-rpicam-apps

```
sudo apt install -y cmake libboost-program-options-dev libdrm-dev libexif-dev
sudo apt install -y meson ninja-build
git clone https://github.com/raspberrypi/rpicam-apps.git
cd rpicam-apps
meson setup build -Denable_libav=disabled -Denable_drm=enabled -Denable_egl=disabled -Denable_qt=disabled -Denable_opencv=disabled -Denable_tflite=disabled -Denable_hailo=disabled
meson compile -C build
sudo meson install -C build
```


## Build
You can build as follows:

```
  mkdir build
  cd build
  cmake ..
  make
```

On very constrained platforms, such as the pi zero 2W, I recommend setting up a cross compiler.  Roughly the easiest way I have found to do this is:
  - Make an ubuntu vm
  - use sbuild/chroot to make a bullseye arm64 environment
  - apt install all needed dependencies

This will be slower than, say, native per core - but given enough cores and ram it will allow libcamera, rpicam-apps, and libcamlite to all build in minutes rather than hours.

## Demo

the code is called from mediamtx to create and rtsp stream
Once built run mediamtx - this will setup 2  simultaneous h264 captures.

```
```

Note this shows an excellent 15fps of both h264 (full 1920x1080 frame rate) and 300x300 lowres h264 at 5fps!  This is acheived in under .12 loading (<12%) of a rpi zero 2w. Very nice.
