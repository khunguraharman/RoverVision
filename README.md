# RoverVision

RoverVision uses the FFmpeg libraries built from `third_party/ffmpeg` to find and decode Linux video capture devices. The preview opens in an X11 window and requests 30 frames per second.

## Connect the Nikon D5500

Connect the camera's mini-HDMI output to a Linux-compatible HDMI capture device, then connect the capture device to the computer. Turn on Live View on the camera. RoverVision lists the capture device by its hardware name, which may be different from the camera model. A direct Nikon USB connection uses PTP and does not expose a standard Linux V4L2 video input.

## Run the preview

On Ubuntu or Raspberry Pi OS, install the build dependencies and initialize the FFmpeg and libdatachannel submodules. CMake builds both libraries from source.

```sh
sudo apt install build-essential cmake libx11-dev libssl-dev libvpx-dev libmicrohttpd-dev
git submodule update --init --recursive third_party/ffmpeg third_party/libdatachannel
make
./build/rovervision-preview --list
```

To configure and build directly with CMake, run `cmake -S . -B build` followed by `cmake --build build`.

Select the capture device from the list and substitute its actual path.

```sh
./build/rovervision-preview --preview /dev/video2
```

If you need to specify a resolution or input format supported by the capture device:

```sh
./build/rovervision-preview --preview /dev/video2 1280x720 mjpeg
```

Press `q` or close the preview window to quit. RoverVision prints the negotiated resolution and any frame rate reported by the device. Actual motion cadence depends on both the HDMI output and the capture device.

## Stream to another device on the LAN

Start the sender on the computer or Pi connected to the camera. With no arguments, RoverVision selects the first accessible video capture input detected by FFmpeg and starts the WebRTC sender.

```sh
./build/rovervision-preview
```

Run `hostname -I` in another terminal to find the sender's LAN IP.
On the receiving computer, start RoverClientApp from its separate repository
with `python3 client.py <sender-ip>`, then open `http://127.0.0.1:8090` on that
computer and select **Connect**.
The sender requests 640×480 at 30 fps by default. For a different camera mode,
specify a device, resolution, and optional input format. Use `--list` to see device paths.

```sh
./build/rovervision-preview --stream /dev/video0 1280x720 mjpeg
```

The sender can run headless. It accepts unauthenticated signaling on TCP 8080 and
sends VP8 video over WebRTC on UDP ports 50000–50100. Use a trusted LAN and, if a
host firewall is active, allow these ports from the LAN. A new connection
replaces the previous viewer. Press Ctrl+C to stop broadcasting.

A custom receiver can send a complete SDP offer with one receive-only VP8 video
track to `POST /offer` using `Content-Type: application/sdp`. Gather ICE candidates
before submitting the offer. The response is the SDP answer with the sender's
LAN candidates. RoverClientApp demonstrates this exchange.
