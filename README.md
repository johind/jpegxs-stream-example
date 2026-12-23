# jpegxs-stream-example

Live 4K video over IP in two small C programs. `jxs-send` encodes JPEG XS and streams it as RTP.
`jxs-receive` reassembles the stream and decodes it. At 2160p50 that is 1.28 Gbit/s in about
108,000 packets a second.

The example shows how three libraries fit together:

```text
jxs-send                                jxs-receive
frames                                  frames
  │ SVT-JPEG-XS encodes                   ▲ SVT-JPEG-XS decodes
  ▼                                       │
codestream                              codestream
  │ libjxsv splits it into payloads       ▲ libjxsv reassembles it
  ▼                                       │
RFC 9134 payloads                       RFC 9134 payloads
  │ librtp writes the RTP header          ▲ librtp parses it
  ▼                                       │
UDP packets, paced ────── network ──────► UDP packets, reordered
```

- [libjxsv](https://github.com/johind/libjxsv) carries JPEG XS in RTP payloads (RFC 9134).
- [librtp](https://github.com/johind/librtp) reads and writes RTP packets (RFC 3550).
- [SVT-JPEG-XS](https://github.com/OpenVisualCloud/SVT-JPEG-XS) encodes and decodes.

Each program is one file, meant to be read from top to bottom: [`jxs-send.c`](jxs-send.c) and
[`jxs-receive.c`](jxs-receive.c).

## Build

You need Linux or macOS, Git, CMake 3.28 or newer, a C and C++ compiler, and NASM on x86. CMake
downloads the three libraries.

```sh
cmake --preset release
cmake --build --preset release --parallel
```

## Stream 4K on your machine

Describe the stream, then start the receiver. `ffplay` shows the picture:

```sh
build/release/jxs-send --format 2160p50 --sdp-only > build/stream.sdp
build/release/jxs-receive build/stream.sdp --output /dev/stdout |
    ffplay -f rawvideo -pixel_format yuv422p10le -video_size 3840x2160 -framerate 50 -i -
```

In a second terminal, send ten seconds of moving color bars:

```sh
build/release/jxs-send --format 2160p50 --frames 500
```

On an Apple M5, both programs together use about 2.7 CPU cores for this and lose no packets. libjxsv
and librtp take about 1% of that; the codec and the kernel's UDP stack take nearly all the rest. If
your machine cannot keep up, try `--format 1080p50` and `-video_size 1920x1080`.

On Linux, raise the socket buffer limit first, or the receiver loses packets at 2160p50:

```sh
sudo sysctl -w net.core.rmem_max=4194304
```

## Send your own video

`--input` takes raw 10-bit 4:2:2 frames in the size of `--format`. FFmpeg can make them:

```sh
ffmpeg -i clip.mov -vf scale=1920:1080,fps=50,format=yuv422p10le -f rawvideo build/clip.yuv
build/release/jxs-send --format 1080p50 --input build/clip.yuv
```

## Send to another host or a group

Give both `jxs-send` commands the same `--to`, and copy the SDP file to the receiver:

```sh
build/release/jxs-send --to 192.0.2.10:5004 --sdp-only > build/stream.sdp
```

`--to` also takes a multicast group, such as `239.255.0.1:5004`. `--interface` then selects the
network interface by its IPv4 address in both programs, and `--ttl` lets packets pass routers.

## Options

| `jxs-send` | |
| --- | --- |
| `--to IPV4:PORT` | Destination. Default `127.0.0.1:5004` |
| `--format` | `180p50`, `1080p50` (default), or `2160p50` |
| `--input FILE` | Send raw `yuv422p10le` frames instead of color bars |
| `--frames N` | Stop after N frames. Default 50, or the whole file |
| `--sdp-only` | Print the SDP and exit |
| `--codestreams FILE` | Also save the encoded frames |

| `jxs-receive STREAM.sdp` | |
| --- | --- |
| `--output FILE` | Write decoded `yuv422p10le` frames |
| `--codestreams FILE` | Write the encoded frames instead |
| `--frames N` | Stop after N frames, and fail if they do not arrive |
| `--idle-timeout-ms N` | With `--frames`, how long to wait for the next frame. Default 5000 |

On exit, the receiver reports lost, late, and dropped packets and frames. It follows one sender, so
restart it when you restart `jxs-send`.

## Tests

```sh
cmake --preset dev && cmake --build --preset dev --parallel && ctest --preset dev
```

The full suite also streams to and from GStreamer and compares every frame byte for byte. It runs in
Docker:

```sh
docker build -t jxs-interop tests/interop
docker run --rm -v "$PWD:/src:ro" jxs-interop
```

## Standards

| Follows | For |
| --- | --- |
| RFC 9134 | JPEG XS payloads for progressive video in sequential codestream mode, and their SDP |
| RFC 3550 | The RTP header |

The example is for controlled networks: it has no RTCP, congestion control, encryption, or error
correction. It is not an SMPTE ST 2110 sender, which would need PTP and measured packet timing.

## License

[Apache License 2.0](LICENSE). Developed with AI assistance. SVT-JPEG-XS and GStreamer have their
own licenses, and none of them grants rights to JPEG XS patents held by others.
