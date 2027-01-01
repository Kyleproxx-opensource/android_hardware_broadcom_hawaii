# Hardware support for Broadcom hawaii (BCM21664), Android 13 Tiramisu

This branch, `lineage-20.0`, is for **Android 13 (Tiramisu)** and is work in progress. The one
for Android 8.1 (Oreo) is `lineage-15.1`, the one for Android 7.1 (Nougat) is `cm-14.1`.

Open replacements for the libraries that Broadcom and Samsung shipped as binaries. Path in the
source tree: `hardware/broadcom/hawaii`. Used and tested on the Samsung GT-S7580 / GT-S7582
(kyleproxx).

| Folder | What it is |
|---|---|
| `gralloc` | Graphics memory |
| `hwcomposer` | Display composition |
| `camera` | Camera HAL |
| `audio` | Audio HAL and its policy file |
| `gps` | GPS HAL, talks to Broadcom's GPS service |
| `libvcodec` | H.264 and MPEG-4 decoder, H.264 encoder for the video hardware |
| `libstagefrighthw` | Connects the video codecs to Android |
| `libuip` | Scaling and colour conversion on the ISP and the 3D block |
| `libbrcm_ril` | Vendor part of the RIL, for one or two SIMs |
| `libcapi2`, `librpc` | Messages to and from the modem |

The OpenGL ES driver has its own repository, `hardware/broadcom/hawaii-gles`, which needs `gralloc`
and `libuip` from here.

Still binary, from the vendor repository, are the small programs that run on the video processor.
The decoders and the encoder load them as firmware. The one for MPEG-4 makes mistakes in some
streams, and so did Broadcom's decoder. `Mpeg4Rewriter` changes pictures with data partitioning, and
B pictures that refer to blocks with a vector for each field, to a form it decodes right. For global
motion with more than one point the CPU helps (`Mpeg4Warp`). Still wrong are the colours of blocks
with a vector for each field in quarter pixels.
