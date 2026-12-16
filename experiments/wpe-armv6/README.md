# Headless WPE probe for Pi Zero W

This ARMv6 shell embeds the distribution's WPE WebKit engine using a 320 × 180 shared-memory backend. It loads one local document with a secure localhost base URL. It uses no account, license requests, network media, display or audio output. Only run the bundled test page. This experimental engine version should stay offline.

## Build and run

Use an ARMv6 hard-float Raspbian build environment with pkg-config, WPE WebKit 2.0 (tested with 2.48.1), WPEBackend-fdo development files, GLib/GIO and their dependencies. Python 3 and FFmpeg with AAC and libopus generate two 250 ms test tones. That step can run on the build PC. For cross-compilation, point the compiler and pkg-config at a matching ARMv6 sysroot.

```sh
make
JSC_useJIT=false ./vxweb probe-test.html
```

Run unprivileged in a session with XDG_RUNTIME_DIR, the WPE helper executables, bubblewrap, xdg-dbus-proxy and the GStreamer codecs available. The hardware test used Clang targeting arm-linux-gnueabihf and unpacked Raspbian packages with transient read-only mounts for WPE helpers and xdg-dbus-proxy. The Makefile is an alternative for a provisioned Linux build environment. No production service needs to change.

Exit 3 means the page completed without reporting Widevine access. Exit 2 indicates a browser failure or watchdog timeout. Exit 0 requires Widevine access, MediaKeys creation and attachment to an audio element. Check the decoded frame counts independently. No result here verifies Spotify playback.

## Experimental engine cross-build

From this directory on Windows run `python fetch.py ../../../vx-eme` and then `.\build.ps1` with a running Linux Docker engine. The fetcher verifies the [WPE release](https://wpewebkit.org/release/wpewebkit-2.48.1.html) and Raspbian trixie ARMv6 packages against their pinned hashes. The Docker volume vx-wpe-2481 holds the Linux build tree and incremental Ninja state. Output goes to ../../../vx-eme/out. Check docker.log for startup problems and build.log for CMake or compilation errors. The script only stages an archive and does not deploy to the Pi.

This first build enables EME and explicitly leaves Thunder disabled. It isolates the JavaScript API check from provider availability. Expect no Widevine support from that configuration alone. Use the same offline probe before and after changing the engine. Keep the packaged browser and its helpers together. Never replace system libraries or use this experimental browser for account login.

## Pi Zero W results

The native shell and web process ran without CPU emulation. On the first audio run the short timers expired during media initialization. With capability checks first and 30 seconds per sample the page returned the following result.

```text
settings MSE=1 EME=1
VX done widevine=no-eme clear=no-eme secure=true mse=true eme=false audio=probably,probably decoded-aac,opus=10241frames,11025frames
```

Both offline buffers contained non-silent samples. The GStreamer warning about missing FDK AAC did not prevent decoding the AAC fixture. This test does not measure sustained real-time throughput.

The settings getter alone is insufficient. JavaScript lacked navigator.requestMediaKeySystemAccess. A custom engine would need ENABLE_ENCRYPTED_MEDIA and a compatible backend. The upstream Thunder Widevine plugin calls widevine::Cdm::initialize and create. The installed Chromium CDM exports CreateCdmInstance and GetCdmVersion instead. Emulating the machine instructions alone cannot bridge these APIs. A compatible licensed provider or integration is needed before testing protected playback.

- [WPE build options](https://github.com/WebKit/WebKit/blob/wpewebkit-2.48.1/Source/cmake/OptionsWPE.cmake)
- [WPE DRM integration](https://wpewebkit.org/about/faq.html)
- [Thunder Widevine plugin](https://github.com/WebPlatformForEmbedded/OCDM-Widevine/blob/master/MediaSystem.cpp)
- [Spotify Web Playback SDK initialization errors](https://developer.spotify.com/personal/documentation/web-playback-sdk/reference)
