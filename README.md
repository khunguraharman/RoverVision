# RoverVision

RoverVision uses the FFmpeg libraries built from `third_party/ffmpeg` to find and decode Linux video capture devices. The preview opens in an X11 window and requests 30 frames per second.

## Connect the Nikon D5500

Connect the camera's mini-HDMI output to a Linux-compatible HDMI capture device, then connect the capture device to the computer. Turn on Live View on the camera. RoverVision lists the capture device by its hardware name, which may be different from the camera model. A direct Nikon USB connection uses PTP and does not expose a standard Linux V4L2 video input.

## Install on Raspberry Pi OS

Copy the `.deb` for your Pi's architecture and OS release to the Pi. Check
`dpkg --print-architecture` and `grep VERSION_CODENAME /etc/os-release` if
you are unsure which package to use.

From the directory containing the package, refresh APT and install the file
using its actual filename. For example, on arm64 Trixie:

```sh
sudo apt update
sudo apt install ./rovervision-preview_0.1.0_trixie_arm64.deb
```

APT installs the required runtime libraries from your
configured repositories. CMake and the source tree are only needed on the
build machine.

```sh
rovervision-preview --list
rovervision-preview --stream /dev/video0 1920x1080 yuyv422
```

Replace `/dev/video0` with the device path shown by `--list`. On Raspberry Pi
OS Lite, use the headless stream and view it on another device as described
below. For a preview window on the Pi, start the command from a desktop
session with X11 support.

## Generate an arm64 Trixie package

On x86-64 Ubuntu, install Docker and QEMU user-mode emulation. The script
builds inside an arm64 Debian Trixie container and installs the build
dependencies there.

```sh
sudo apt update
sudo apt install docker.io qemu-user-binfmt
git submodule update --init --recursive third_party/ffmpeg third_party/libdatachannel third_party/opus third_party/webrtc-audio-processing
./scripts/build-pi-deb.sh trixie
```

If your user cannot access the Docker daemon, run the last command with
`sudo`. If Docker reports an `exec format error`, check that ARM64 emulation
is registered and enabled with `cat /proc/sys/fs/binfmt_misc/qemu-aarch64`.

On an arm64 Debian or Raspberry Pi OS Trixie machine, the script builds
directly. Install these dependencies on that machine first.

```sh
sudo apt install build-essential cmake ninja-build meson libabsl-dev libsdl3-dev dpkg-dev file git libx11-dev libssl-dev libvpx-dev libx264-dev libmicrohttpd-dev libasound2-dev pkg-config libgpiod-dev
git submodule update --init --recursive third_party/ffmpeg third_party/libdatachannel third_party/opus third_party/webrtc-audio-processing
./scripts/build-pi-deb.sh trixie
```

The script writes the release-specific `.deb` to `build-pi-packages/`. Copy
the file to the Pi and install it using APT as shown above. Set `JOBS` to
adjust the parallel job limit for Ninja and for FFmpeg’s Make build (each defaults to four).

## Run the preview from a source build

On Ubuntu or Raspberry Pi OS, install the build dependencies and initialize the FFmpeg, libdatachannel, Opus, and WebRTC Audio Processing submodules. CMake builds these libraries from source.

```sh
sudo apt install build-essential cmake ninja-build meson libabsl-dev libsdl3-dev libx11-dev libssl-dev libvpx-dev libmicrohttpd-dev libasound2-dev pkg-config libgpiod-dev
git submodule update --init --recursive third_party/ffmpeg third_party/libdatachannel third_party/opus third_party/webrtc-audio-processing
cmake -S . -B build-ninja -G Ninja
cmake --build build-ninja
./build-ninja/rovervision-preview --list
```

Ninja builds RoverVision and its CMake dependencies. FFmpeg uses GNU Make with
four parallel jobs by default. Set `-DROVERVISION_FFMPEG_JOBS=<count>` when
configuring to change that limit.

Select the capture device from the list and substitute its actual path.

```sh
./build-ninja/rovervision-preview --preview /dev/video2
```

If you need to specify a resolution or input format supported by the capture device:

```sh
./build-ninja/rovervision-preview --preview /dev/video2 1280x720 mjpeg
```

Press `q` or close the preview window to quit. RoverVision prints the negotiated resolution and any frame rate reported by the device. Actual motion cadence depends on both the HDMI output and the capture device.

## Build with H.264 streaming

The shared CMake presets use Ninja and require CMake 3.20 or later.
Build the default VP8 sender with `cmake --preset vp8` and
`cmake --build --preset vp8`. For H.264, install the x264 development package
and use the `h264` preset:

```sh
sudo apt install libx264-dev
cmake --preset h264
cmake --build --preset h264
```

The arm64 Debian package script enables H.264 by default. To package the VP8
build, run `ROVERVISION_ENABLE_H264=OFF ./scripts/build-pi-deb.sh trixie`.
Builds for the same release and version use the same output package filename.

Launch the sender with the usual streaming command. The viewer must offer
H.264 constrained baseline with packetization mode 1 and a level high enough
for the selected capture mode. The H.264 build links directly to GPL-licensed
x264. Review the licensing requirements before distributing that build.

## Stream to another device on the LAN

Start the sender on the computer or Pi connected to the camera. Use
`rovervision-preview` for the installed package, or
`./build-ninja/rovervision-preview` from a source build. With no arguments or just `--stream`,
RoverVision runs the equivalent of `rovervision-preview --stream /dev/video0 1920x1080 yuyv422`.

```sh
rovervision-preview
```

Run `hostname -I` in another terminal to find the sender's LAN IP.
On the receiving computer, start RoverClientApp from its separate repository
with `python3 client.py <sender-ip>`, then open `http://127.0.0.1:8090` on that
computer and select **Connect**.
The sender requests 30 fps. If you specify a device without a resolution, it requests 640×480. For a different camera mode,
specify a device, resolution, and optional input format. Use `--list` to see device paths.

```sh
rovervision-preview --stream /dev/video0 1280x720 mjpeg
```

RoverVision automatically uses the ALSA capture input when there is exactly one
on the same USB device as the selected video input. For the Nikon D5500, this
carries the camera microphone when the camera sends live audio over HDMI and
the HDMI capture device exposes that audio to Linux. To select the HDMI capture
input explicitly, find its card and device numbers with `arecord -l` (from
`alsa-utils`) and substitute those numbers in the example below.

```sh
rovervision-preview --stream /dev/video0 1280x720 mjpeg --audio plughw:2,0
```

RoverVision logs the ALSA input it opens. Use the player controls in
RoverClientApp to start playback or adjust the volume if needed.

The sender can run headless. It accepts unauthenticated signaling on TCP 8080 and
sends VP8 or H.264 video and, when available, Opus audio over WebRTC on UDP ports 50000–50100. Use a trusted LAN and, if a
host firewall is active, allow these ports from the LAN. A new connection
replaces the previous viewer. Press Ctrl+C to stop broadcasting.

A custom receiver can send a complete SDP offer with one receive-only video
track and an optional receive-only Opus audio track to `POST /offer` using
`Content-Type: application/sdp`. Gather ICE candidates
before submitting the offer. The response is the SDP answer with the sender's
LAN candidates. RoverClientApp demonstrates this exchange.

## Receive RoverClientApp video and audio

Both builds decode incoming H.264. CMake drives the pinned APM 2.1 Meson build
via ExternalProject and links its static archive. Install SDL3 and Abseil
20240722 or newer before configuring. Meson dependency downloads are disabled.

Run this from the Pi's graphical session to listen without a camera or mic:

```sh
rovervision-preview --listen
```

RoverClientApp initiates the connection. POST the complete SDP offer, including
ICE candidates, to `http://<pi-ip>:8080/offer` as `application/sdp`. Apply the
response as the remote answer. Offer a send-only H.264 track (90 kHz, RTP
packetization mode 1, in-band SPS/PPS and periodic keyframes) and optionally
send-only Opus (48 kHz). SDL3 opens a resizable window on the first decoded
frame. Closing it or pressing Ctrl+C stops the program. Use a trusted LAN.

For two-way calls run the normal `--stream` mode with the H.264 build and
offer compatible sendrecv H.264 and Opus tracks. If sending VP8 from the Pi,
use separate recvonly VP8 and sendonly H.264 video sections. A single
sendrecv video section with incompatible outbound codec or profile will
receive H.264 on the Pi only. Existing recvonly clients need no display.

Audio uses the default ALSA output. To route to HDMI, choose an output from
`aplay -L` and set `ROVERVISION_AUDIO_OUTPUT` before launch, for example:

```sh
ROVERVISION_AUDIO_OUTPUT=plughw:1,0 rovervision-preview --stream
```

During duplex playback, the Pi feeds the speaker PCM to WebRTC AEC3 and
processes the microphone in 10 ms blocks before Opus encoding. Audio from
other applications is outside this reference. Test simultaneous speech on
the actual display and microphone to check for residual echo.

With Python `aiortc` installed and port 8080 free, run
`python3 tests/webrtc_listen.py build-h264/rovervision-preview` for a
headless two-connection smoke test with dummy video and null audio.

## Focus and record GPIO controls

When streaming starts, RoverVision requests BCM GPIO 27 (physical header pin 13)
for focus and BCM GPIO 17 (physical header pin 11) for shutter. Both outputs start
low. Each focus command drives GPIO 27 high for 200 ms. Each record command
drives GPIO 17 and GPIO 27 high together for 200 ms to simulate a full
shutter press. Both outputs return low after each press.

RoverClientApp sends `POST /focus` for autofocus and `POST /record` to toggle
recording on the camera. Both requests use `Content-Type: application/json` and
the body `{}`. The server returns HTTP 204 after releasing the outputs, or HTTP 409
if another camera pulse is already in progress.

The default GPIO device is `/dev/gpiochip0`. Set `ROVERVISION_GPIO_CHIP` to the
device path for the Pi's header GPIO controller if it uses a different device.
The RoverVision process needs access to that device. If the lines cannot be
requested at startup, streaming remains available and GPIO commands return
HTTP 503.
