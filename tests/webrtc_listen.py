"""Headless LAN loopback smoke test. Requires aiortc and a built executable."""

import asyncio
import os
import subprocess
import sys
import urllib.request

from aiortc import (AudioStreamTrack, RTCConfiguration, RTCPeerConnection,
                    RTCRtpSender, RTCSessionDescription, VideoStreamTrack)


async def send_offer():
    peer = RTCPeerConnection(RTCConfiguration(iceServers=[]))
    try:
        video = peer.addTransceiver(VideoStreamTrack(), direction="sendonly")
        video.setCodecPreferences([c for c in RTCRtpSender.getCapabilities("video").codecs
                                   if c.mimeType == "video/H264"])
        peer.addTransceiver(AudioStreamTrack(), direction="sendonly")
        await peer.setLocalDescription(await peer.createOffer())
        request = urllib.request.Request(
            "http://127.0.0.1:8080/offer", peer.localDescription.sdp.encode(),
            {"Content-Type": "application/sdp"})
        with urllib.request.urlopen(request, timeout=5) as response:
            answer = response.read().decode()
        assert answer.count("a=recvonly") == 2, answer
        await peer.setRemoteDescription(RTCSessionDescription(answer, "answer"))
        await asyncio.sleep(2)
        assert peer.connectionState == "connected", peer.connectionState
    finally:
        await peer.close()


async def main():
    env = dict(os.environ, SDL_VIDEODRIVER="dummy", ROVERVISION_AUDIO_OUTPUT="null",
               ROVERVISION_GPIO_CHIP="/dev/null")
    server = subprocess.Popen([sys.argv[1], "--listen"], env=env,
                              stderr=subprocess.PIPE, text=True)
    try:
        await asyncio.sleep(0.4)
        assert server.poll() is None
        await send_offer()
        await send_offer()
    finally:
        server.terminate()
        log = server.communicate(timeout=5)[1]
        print(log)
    assert server.returncode == 0
    assert log.count("Displaying incoming H.264 video") == 2
    assert log.count("Playing Opus on ALSA null") == 2


if __name__ == "__main__":
    asyncio.run(main())
