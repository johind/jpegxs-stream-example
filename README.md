# jpegxs-stream-example

Two C programs that stream JPEG XS video over RTP in real time, up to 2160p50, as a starting point
for your own application. `jxs-send` encodes and sends, and `jxs-receive` reassembles and decodes.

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

- [libjxsv](https://github.com/johind/libjxsv) splits JPEG XS codestreams into RTP payloads
  and reassembles them (RFC 9134).
- [librtp](https://github.com/johind/librtp) writes and parses the RTP headers (RFC 3550).
- [SVT-JPEG-XS](https://github.com/OpenVisualCloud/SVT-JPEG-XS) encodes and decodes.

[`jxs-send.c`](jxs-send.c) and [`jxs-receive.c`](jxs-receive.c) contain the rest: sockets, SDP
files, packet timing and order, and the command line. Each opens with a list of the steps it takes.

## Building

You need Linux or macOS, Git, CMake 3.28 or newer, a C and C++ compiler, and NASM on x86. CMake
downloads the three libraries, so the first build needs a network connection.

```sh
cmake --preset release
cmake --build --preset release --parallel
```

## Running

On Linux, first raise the socket buffer limit, or the receiver loses packets at 2160p50:

```sh
sudo sysctl -w net.core.rmem_max=4194304
```

The receiver learns the address and the video format from an SDP file, which `jxs-send` writes. The
decoded video goes to `ffplay`, the player that comes with FFmpeg:

```sh
build/release/jxs-send --format 2160p50 --sdp-only > build/stream.sdp
build/release/jxs-receive build/stream.sdp --output /dev/stdout |
    ffplay -f rawvideo -pixel_format yuv422p10le -video_size 3840x2160 -framerate 50 -i -
```

In a second terminal, send ten seconds of moving color bars:

```sh
build/release/jxs-send --format 2160p50 --frames 500
```

Restart the receiver before each new run of `jxs-send`, because it follows only the first stream.

The stream is 1.28 Gbit/s, or about 109,000 packets a second. On an Apple M5, both programs together
use about 2.7 CPU cores and lose no packets. The codec and the kernel's UDP stack take nearly all of
that, and libjxsv and librtp less than 1%. If your machine cannot keep up, change both `jxs-send`
commands to `--format 1080p50`, and `ffplay` to `-video_size 1920x1080`.

## Sending

`jxsv_picture_segment_build` puts the metadata that RFC 9134 requires in front of the encoded frame,
which makes the `picture` below. libjxsv returns it one payload at a time, and librtp writes an RTP
header for each. `writev` sends the RTP header, the payload header, and the data as one datagram:

```c
const jxsv_frame frame = {{picture, NULL}, {size, 0}};
jxsv_status status = jxsv_packetizer_begin_frame(&packetizer, &frame);

jxsv_packetizer_packet payload;
while (status == JXSV_STATUS_OK &&
       (status = jxsv_packetizer_next(&packetizer, &payload)) == JXSV_STATUS_OK)
{
    uint8_t rtp[RTP_FIXED_HEADER_SIZE];
    size_t rtp_size;
    header.marker = payload.marker;
    if (rtp_header_write(&header, rtp, sizeof(rtp), &rtp_size) != RTP_STATUS_OK)
        break;
    ++header.sequence_number;

    const struct iovec parts[] = {{rtp, rtp_size},
                                  {payload.payload_header, JXSV_PAYLOAD_HEADER_SIZE},
                                  {(void *)payload.data, payload.data_size}};
    writev(udp, parts, 3);
}
```

The program also paces the packets. It sends them in groups of four, spread evenly over the 20 ms of
a frame. When it falls a little behind, it catches up gradually instead of in one burst.

## Receiving

`rtp_packet_parse` reads the RTP header of each datagram, and `jxsv_depacketizer_push` collects the
payloads until it can return a complete frame:

```c
rtp_packet_view packet;
if (rtp_packet_parse(datagram, datagram_size, &packet) != RTP_STATUS_OK)
    return;

const jxsv_depacketizer_packet payload = {packet.payload, packet.payload_size,
                                          packet.sequence_number, packet.timestamp, packet.marker};
jxsv_depacketizer_result frame;
if (jxsv_depacketizer_push(&depacketizer, &payload, &frame) == JXSV_STATUS_COMPLETE &&
    frame.codestream_status == JXSV_STATUS_OK)
    decode(frame.codestream.data, frame.codestream.size);
```

Both libraries check every length, so the datagrams can come straight from the network. After a
loss, libjxsv drops the damaged frame and resumes with the next one by itself.

Between the two calls, the program puts packets that arrive out of order back in sequence. It stops
waiting for a missing one when a packet 64 places later arrives, or after 100 ms without any packet.
Decoding runs on a second thread, so a slow frame does not hold up the socket.

## Input

`jxs-send --input` sends a raw video file instead of the color bars. The file holds `yuv422p10le`
frames in limited-range BT.709, in the size of `--format` and at 50 frames per second. FFmpeg can
convert a clip to that:

```sh
ffmpeg -i clip.mov -f rawvideo \
    -vf scale=1920:1080:out_color_matrix=bt709:out_range=tv,fps=50,format=yuv422p10le build/clip.yuv
```

Start the receiver with an SDP file for the same format:

```sh
build/release/jxs-send --format 1080p50 --sdp-only > build/stream.sdp
build/release/jxs-receive build/stream.sdp --output build/received.yuv
```

Then send the clip from a second terminal:

```sh
build/release/jxs-send --format 1080p50 --input build/clip.yuv
```

When `jxs-send` has finished, stop the receiver with Ctrl-C.

## Network

To send to another host, write an SDP file with the address of that host:

```sh
build/release/jxs-send --to 192.0.2.10:5004 --sdp-only > build/stream.sdp
```

Copy the file there and start the receiver with it. Then send with the same `--to`.

`--to` also takes a multicast group, such as `239.255.0.1:5004`. The SDP file then names the sender
as the only source, and the receiver ignores packets from any other address.

The example is for controlled networks: it has no RTCP, congestion control, encryption, or error
correction.

## Options

| `jxs-send` | |
| --- | --- |
| `--to IPV4:PORT` | Destination. Default `127.0.0.1:5004` |
| `--interface IPV4` | Multicast only: send from the interface with this address |
| `--ttl N` | Multicast only: time to live. The default of 1 stays on the local network |
| `--format NAME` | `180p50`, `1080p50` (default), or `2160p50` |
| `--input FILE` | Send raw `yuv422p10le` frames instead of color bars |
| `--frames N` | Stop after N frames. Default 50, or the whole `--input` file |
| `--sdp-only` | Print the SDP and exit |
| `--codestreams FILE` | Also save the encoded frames |

| `jxs-receive STREAM.sdp` | |
| --- | --- |
| `--output FILE` | Write decoded `yuv422p10le` frames. Give either this or `--codestreams` |
| `--codestreams FILE` | Write the encoded frames instead |
| `--interface IPV4` | Multicast only: receive on the interface with this address |
| `--frames N` | Stop after N frames, and fail if they do not arrive. Default: run until Ctrl-C |
| `--idle-timeout-ms N` | With `--frames`, how many milliseconds to wait for the next frame. Default 5000 |

On exit, the receiver prints how many frames it received and how many packets were missing or late.

## Standards

| Follows | For |
| --- | --- |
| RFC 9134 | JPEG XS payloads for progressive video in sequential codestream mode, and their SDP |
| RFC 3550 | The RTP header |
| RFC 8866 | The SDP that `jxs-send` writes |
| RFC 4570 | The multicast source filter in that SDP |

The example is not an SMPTE ST 2110 sender, which needs PTP support and guaranteed packet timing.

## Testing

```sh
cmake --preset dev && cmake --build --preset dev --parallel && ctest --preset dev
```

This needs Python 3. It streams between the two programs and covers packet loss, reordering, and
invalid SDP files. On Linux, raise the socket buffer limit first, as under [Running](#running).

The full suite also streams to and from GStreamer and compares every frame. It runs in Docker, and
building the image takes several minutes the first time:

```sh
docker build -t jxs-interop tests/interop
docker run --rm -v "$PWD:/src:ro" jxs-interop
```

[AGENTS.md](AGENTS.md) covers contributing.

## Status

Developed with AI assistance. Licensed under the [Apache License 2.0](LICENSE), which does not cover
JPEG XS patents held by others. SVT-JPEG-XS and GStreamer have their own licenses.
