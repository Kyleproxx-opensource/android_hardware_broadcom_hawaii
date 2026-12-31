# Hardware support for Broadcom hawaii (BCM21664)

Open replacements for the libraries that Broadcom and Samsung shipped as binaries. Path in the
source tree: `hardware/broadcom/hawaii`. Used and tested on the Samsung GT-S7580 / GT-S7582
(kyleproxx).

| Folder | What it is |
|---|---|
| `gralloc` | Graphics memory |
| `hwcomposer` | Display composition |
| `camera` | Camera HAL |
| `audio` | Audio HAL and its policy file |
| `libvcodec` | H.264 decoder and encoder for the video hardware |
| `libstagefrighthw` | Connects the video codecs to Android |
| `libuip` | Scaling and colour conversion on the ISP and the 3D block |
| `libbrcm_ril` | Vendor part of the RIL, for one or two SIMs |
| `libcapi2`, `librpc` | Messages to and from the modem |

The OpenGL ES driver has its own repository, `hardware/broadcom/hawaii-gles`, which needs `gralloc`
and `libuip` from here.

The MPEG-4 decoder is still Broadcom's binary, from the vendor repository. So are the two small
programs that run on the video processor, which the H.264 decoder and encoder load as firmware.
