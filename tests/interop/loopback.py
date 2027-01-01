import argparse
from contextlib import ExitStack, contextmanager
from pathlib import Path
import os
import select
import signal
import socket
import struct
import subprocess
import tempfile
import time


HOST = "127.0.0.1"
FRAME_COUNT = 3
TIMEOUT = 5
SMALL = ("--format", "180p50")
HD = ("--format", "1080p50")
UHD = ("--format", "2160p50")


def require(condition, detail):
    if not condition:
        raise AssertionError(detail)


@contextmanager
def receive(receiver, sdp, option, output, frames, *extra_args):
    with subprocess.Popen(
        [receiver, sdp, option, output, "--frames", str(frames), *extra_args], stderr=subprocess.PIPE
    ) as process:
        try:
            require(select.select([process.stderr], [], [], TIMEOUT)[0], "receiver did not bind")
            line = process.stderr.readline()
            if line.startswith(b"the system limits the socket buffer"):
                line = process.stderr.readline()
            require(line.startswith(b"listening on UDP port "), f"receiver startup: {line!r}")
            yield process
        finally:
            if process.poll() is None:
                process.kill()


def finish(process):
    _, log = process.communicate(timeout=TIMEOUT)
    require(process.returncode == 0, log.decode(errors="replace"))
    return log


def distinct_frames(payload):
    require(len(payload) > 0 and len(payload) % FRAME_COUNT == 0, "wrong encoder output size")
    size = len(payload) // FRAME_COUNT
    frames = [payload[i:i + size] for i in range(0, len(payload), size)]
    require(len(set(frames)) == FRAME_COUNT, "the pattern must distinguish frame order")
    return frames


def capture(sender, temporary, picture=SMALL):
    reference = temporary / "encoder.jxs"
    sdp = temporary / "sender.sdp"
    packets = []
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        # Read while the sender runs: three 1080p frames would overflow the buffer. The buffer
        # absorbs this loop's scheduling delays, up to Linux's net.core.rmem_max.
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 * 1024 * 1024)
        granted = sock.getsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF)
        sock.bind((HOST, 0))
        sock.settimeout(TIMEOUT)
        port = sock.getsockname()[1]
        with sdp.open("wb") as description, subprocess.Popen(
                [sender, "--to", f"{HOST}:{port}", *picture, "--frames", str(FRAME_COUNT),
                 "--codestreams", reference], stdout=description) as proc:
            try:
                for _ in range(FRAME_COUNT):
                    frame = []
                    while True:
                        try:
                            datagram = sock.recv(65536)
                        except socket.timeout:
                            raise AssertionError(f"capture stalled with a {granted}-byte receive "
                                                 "buffer; a larger one avoids drops") from None
                        frame.append(datagram)
                        if datagram[1] & 0x80:
                            break
                    packets.append(frame)
                require(proc.wait(timeout=TIMEOUT) == 0, "sender failed during capture")
            finally:
                if proc.poll() is None:
                    proc.kill()
    return port, sdp, reference.read_bytes(), packets


def local(sender, receiver, temporary, picture=SMALL):
    port, = available_ports(1)
    destination = [sender, "--to", f"{HOST}:{port}", *picture]
    sdp = temporary / "sender.sdp"
    sdp.write_bytes(subprocess.check_output(destination + ["--sdp-only"], timeout=TIMEOUT))
    reference = temporary / "encoder.jxs"
    output = temporary / "received.jxs"
    with receive(receiver, sdp, "--codestreams", output, FRAME_COUNT) as process:
        subprocess.run(destination + ["--frames", str(FRAME_COUNT), "--codestreams", reference],
                       stdout=subprocess.DEVNULL, check=True, timeout=TIMEOUT)
        log = finish(process)
    distinct_frames(reference.read_bytes())
    require(output.read_bytes() == reference.read_bytes(), "received codestreams differ")
    require(b"frames=3 missing=0 duplicates=0 late=0" in log, log)
    return sdp, reference


def uhd(sender, receiver, temporary):
    sdp, reference = local(sender, receiver, temporary, UHD)
    for parameter in ("width=3840", "height=2160", "exactframerate=50", "level=4k-2"):
        require(parameter in sdp.read_text(), sdp.read_text())
    require(reference.stat().st_size == FRAME_COUNT * 3840 * 2160 * 3 // 8,
            "wrong 2160p codestream size")


def rate(sender, receiver, temporary):
    """Both programs must hold 50 fps, although packets are closer than a sleep is accurate."""
    port, = available_ports(1)
    command = [sender, "--to", f"{HOST}:{port}", *HD]
    sdp = temporary / "sender.sdp"
    sdp.write_bytes(subprocess.check_output(command + ["--sdp-only"], timeout=TIMEOUT))
    frames = 100
    # Ten frames of slack, because a busy host may lose packets.
    with receive(receiver, sdp, "--output", os.devnull, frames - 10) as process:
        start = time.monotonic()
        subprocess.run(command + ["--frames", str(frames)], stdout=subprocess.DEVNULL,
                       check=True, timeout=3 * TIMEOUT)
        elapsed = time.monotonic() - start
        log = finish(process)
    require(elapsed < 1.25 * frames / 50, f"{frames} frames took {elapsed:.2f} s")
    require(b"dropped=0" in log, log)


def multicast(sender, receiver, temporary):
    port, = available_ports(1)
    # An administratively scoped group (RFC 5771 section 10), unique to this run's port.
    group = f"239.255.{port >> 8}.{port & 0xff}"
    command = [sender, "--to", f"{group}:{port}", "--interface", HOST, *SMALL]
    sdp = temporary / "multicast.sdp"
    sdp.write_bytes(subprocess.check_output(command + ["--sdp-only"], timeout=TIMEOUT))
    lines = sdp.read_text().splitlines()
    require(f"c=IN IP4 {group}/1" in lines, lines)
    require(f"a=source-filter: incl IN IP4 {group} {HOST}" in media_lines(sdp), lines)

    reference = temporary / "encoder.jxs"
    output = temporary / "received.jxs"
    with receive(receiver, sdp, "--codestreams", output, FRAME_COUNT, "--interface", HOST) as proc:
        subprocess.run(command + ["--frames", str(FRAME_COUNT), "--codestreams", reference],
                       stdout=subprocess.DEVNULL, check=True, timeout=TIMEOUT)
        log = finish(proc)
    require(reference.stat().st_size > 0 and output.read_bytes() == reference.read_bytes(),
            "multicast codestream differs")
    require(b"frames=3 missing=0 duplicates=0 late=0" in log, log)

    # A receiver that filters for another source must ignore this sender.
    sdp.write_text(sdp.read_text().replace(f"{group} {HOST}", f"{group} 127.0.0.2"))
    with receive(receiver, sdp, "--codestreams", output, 1, "--interface", HOST,
                 "--idle-timeout-ms", "1000") as proc:
        subprocess.run(command + ["--frames", str(FRAME_COUNT)], stdout=subprocess.DEVNULL,
                       check=True, timeout=TIMEOUT)
        _, log = proc.communicate(timeout=TIMEOUT)
    require(proc.returncode != 0 and b"frames=0 missing=0" in log,
            f"accepted a filtered source: {proc.returncode}, {log!r}")

    # The media-level filter replaces a session-level one for another source.
    lines = sdp.read_text().replace(f"{group} 127.0.0.2", f"{group} {HOST}").splitlines()
    lines.insert(lines.index(next(l for l in lines if l.startswith("m="))),
                 "a=source-filter: incl IN IP4 * 127.0.0.2")
    sdp.write_text("\r\n".join(lines) + "\r\n")
    with receive(receiver, sdp, "--codestreams", output, 1, "--interface", HOST) as proc:
        subprocess.run(command + ["--frames", str(FRAME_COUNT)], stdout=subprocess.DEVNULL,
                       check=True, timeout=TIMEOUT)
        log = finish(proc)
    require(b"frames=1 missing=0" in log, log)


def raw_hd(sender, receiver, temporary):
    width, height = 1920, 1080
    pixels = width * height
    raw = temporary / "source.yuv"
    luma_values = (128, 448, 768)
    cb, cr = 320, 640
    chroma = struct.pack("<H", cb) * (pixels // 2) + struct.pack("<H", cr) * (pixels // 2)
    with raw.open("wb") as source:
        for luma in luma_values:
            source.write(struct.pack("<H", luma) * pixels)
            source.write(chroma)

    port, = available_ports(1)
    destination = [sender, "--to", f"{HOST}:{port}"]
    command = destination + ["--input", raw]
    sdp = temporary / "sender.sdp"
    description = subprocess.check_output(command + ["--sdp-only"], timeout=TIMEOUT)
    for parameter in (b"width=1920", b"height=1080", b"exactframerate=50", b"level=2k-1"):
        require(parameter in description, description)
    sdp.write_bytes(description)

    reference = temporary / "encoder.jxs"
    output = temporary / "received.jxs"
    with receive(receiver, sdp, "--codestreams", output, FRAME_COUNT) as process:
        subprocess.run(command + ["--codestreams", reference], stdout=subprocess.DEVNULL,
                       check=True, timeout=TIMEOUT)
        log = finish(process)
    frame_bytes = pixels * 3 // 8
    expected = reference.read_bytes()
    require(len(expected) == FRAME_COUNT * frame_bytes, "wrong number of encoded 1080p frames")
    distinct_frames(expected)
    require(output.read_bytes() == expected, "1080p codestreams differ")
    require(b"frames=3 missing=0 duplicates=0 late=0" in log, log)

    decoded = temporary / "decoded.yuv"
    with receive(receiver, sdp, "--output", decoded, FRAME_COUNT) as process:
        subprocess.run(command, stdout=subprocess.DEVNULL, check=True, timeout=TIMEOUT)
        log = finish(process)
    require(b"frames=3 missing=0 duplicates=0 late=0" in log, log)
    raw_frame_bytes = 4 * pixels
    require(decoded.stat().st_size == FRAME_COUNT * raw_frame_bytes, "wrong 1080p YUV size")
    with decoded.open("rb") as image:
        for index, luma in enumerate(luma_values):
            for offset, sample in ((0, luma), (2 * pixels, cb), (3 * pixels, cr)):
                image.seek(index * raw_frame_bytes + offset)
                actual, = struct.unpack("<H", image.read(2))
                require(abs(actual - sample) <= 4, f"frame {index}, plane offset {offset}: {actual}")

    result = subprocess.run(command + ["--frames", "4"], capture_output=True, timeout=TIMEOUT)
    require(result.returncode != 0 and b"raw input has 3 frames" in result.stderr, result.stderr)

    with raw.open("ab") as source:
        source.write(b"\0")
    result = subprocess.run(command, capture_output=True, timeout=TIMEOUT)
    require(result.returncode != 0 and b"complete 1920x1080" in result.stderr, result.stderr)


def replay(case, sender, receiver, temporary):
    port, sdp, expected, packets = capture(sender, temporary)
    frames = distinct_frames(expected)

    missing, duplicates, late = 0, 0, 0
    wire = [packet for frame in packets for packet in frame]
    if case == "reorder":
        # Place the gap across the 16-bit wrap and exercise both duplicate categories.
        wire = [p[:2] + struct.pack("!H", (65534 + i) % 65536) + p[4:]
                for i, p in enumerate(wire)]
        wire[:3] = [wire[0], wire[2], wire[2], wire[1], wire[0]]
        duplicates, late = 1, 1
    elif case == "loss":
        # The tail fits in the window, so the last frame waits until the stream is quiet.
        del wire[len(packets[0]) + 4]
        del frames[1]
        missing = 1

    output = temporary / "received.jxs"
    with receive(receiver, sdp, "--codestreams", output, len(frames)) as process:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            for packet in wire:
                sock.sendto(packet, (HOST, port))
        log = finish(process)
    require(output.read_bytes() == b"".join(frames), f"{case}: recovered codestream differs")
    summary = f"frames={len(frames)} missing={missing} duplicates={duplicates} late={late}"
    require(summary.encode() in log, f"expected {summary!r}, got {log!r}")


def window(sender, receiver, temporary):
    """A late packet is recovered while fewer than 64 others have overtaken it."""
    port, sdp, expected, packets = capture(sender, temporary, HD)
    frames = distinct_frames(expected)
    output = temporary / "received.jxs"
    for overtaken_by, lost in ((63, 0), (64, 1)):
        wire = [packet for frame in packets for packet in frame]
        wire.insert(5 + overtaken_by, wire.pop(5))
        start = time.monotonic()
        with receive(receiver, sdp, "--codestreams", output, FRAME_COUNT - lost) as process:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
                for i, packet in enumerate(wire):
                    sock.sendto(packet, (HOST, port))
                    if i % 16 == 0:
                        time.sleep(0.0005)
            log = finish(process)
        require(time.monotonic() - start < TIMEOUT - 1, "waited for the idle timeout")
        require(output.read_bytes() == b"".join(frames[lost:]), f"{overtaken_by}: frames differ")
        require(f"missing={lost} duplicates=0 late={lost}".encode() in log, log)


def make_sdp(sender, port, sdp):
    with sdp.open("wb") as description:
        subprocess.run([sender, "--to", f"{HOST}:{port}", *SMALL, "--sdp-only"],
                       stdout=description, check=True, timeout=TIMEOUT)


def capture_failure(sender, receiver, temporary):
    port, = available_ports(1)
    sdp = temporary / "capture.sdp"
    output = temporary / "capture.jxs"
    make_sdp(sender, port, sdp)
    with receive(receiver, sdp, "--codestreams", output, 2, "--idle-timeout-ms", "1000") as proc:
        subprocess.run([sender, "--to", f"{HOST}:{port}", *SMALL, "--frames", "1"],
                       stdout=subprocess.DEVNULL, check=True, timeout=TIMEOUT)
        _, log = proc.communicate(timeout=TIMEOUT)
        require(proc.returncode != 0 and b"received 1 of 2 frames" in log,
                f"short finite capture: {proc.returncode}, {log!r}")
    # Packets the receiver ignores, such as a restarted sender's, do not keep it waiting.
    with receive(receiver, sdp, "--codestreams", output, 1, "--idle-timeout-ms", "500") as proc:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            deadline = time.monotonic() + 2
            while proc.poll() is None and time.monotonic() < deadline:
                sock.sendto(b"not RTP", (HOST, port))
                time.sleep(0.02)
        require(proc.poll() is not None, "ignored packets extended the idle timeout")
    with receive(receiver, sdp, "--codestreams", output, 2) as proc:
        proc.send_signal(signal.SIGINT)
        _, log = proc.communicate(timeout=TIMEOUT)
        require(proc.returncode != 0 and b"incomplete capture" in log,
                f"interrupted finite capture: {proc.returncode}, {log!r}")
    # Closing a player ends the receiver, even with no later frame to notice it on.
    with subprocess.Popen([receiver, sdp, "--output", "/dev/stdout"], stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE) as proc:
        try:
            while b"listening" not in proc.stderr.readline():
                require(proc.poll() is None, "receiver did not bind")
            subprocess.run([sender, "--to", f"{HOST}:{port}", *SMALL, "--frames", "8"],
                           stdout=subprocess.DEVNULL, check=True, timeout=TIMEOUT)
            proc.stdout.close()
            proc.wait(timeout=TIMEOUT)
        finally:
            proc.kill()


def size(sender, receiver, temporary):
    """The payload's size prevails over the SDP's (RFC 9134 section 8.1), which may leave it out."""
    port, sdp, expected, packets = capture(sender, temporary)
    text = sdp.read_text()
    require("width=320;height=180;" in text, text)
    output = temporary / "received.jxs"
    for replacement, report in (("width=640;height=180;", b"another width than the SDP"),
                                ("", b"")):
        sdp.write_text(text.replace("width=320;height=180;", replacement))
        with receive(receiver, sdp, "--codestreams", output, FRAME_COUNT) as proc:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
                for packet in (packet for frame in packets for packet in frame):
                    sock.sendto(packet, (HOST, port))
            log = finish(proc)
        require(output.read_bytes() == expected, f"{replacement!r}: codestreams differ")
        require(report in log and log.count(b"than the SDP") == bool(report), log)

    # The output holds one size: a 1080p frame that continues the stream is rejected.
    sequence, timestamp, ssrc = struct.unpack_from("!HII", packets[0][-1], 2)
    larger = [packet[:2] + struct.pack("!HII", (sequence + 1 + i) % 65536,
                                       (timestamp + 1800) % (1 << 32), ssrc) + packet[12:]
              for i, packet in enumerate(capture(sender, temporary, HD)[3][1])]
    sdp.write_text(text)
    with receive(receiver, sdp, "--output", os.devnull, 2, "--idle-timeout-ms", "1000") as proc:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            for packet in packets[0] + larger:
                sock.sendto(packet, (HOST, port))
        _, log = proc.communicate(timeout=TIMEOUT)
    require(proc.returncode != 0 and b"frames=1 missing=0" in log and b"rejected=1" in log,
            f"accepted a change of size: {proc.returncode}, {log!r}")


def invalid_sdp(sender, receiver, temporary):
    port, = available_ports(1)
    sdp = temporary / "stream.sdp"
    output = temporary / "capture.jxs"
    make_sdp(sender, port, sdp)
    unicast = sdp.read_text()
    lines = unicast.splitlines()
    for attribute in ("a=rtpmap:96", "a=fmtp:96"):
        malformed = [attribute if line.startswith(attribute + " ") else line for line in lines]
        sdp.write_text("\n".join(malformed) + "\n")
        result = subprocess.run([receiver, sdp, "--codestreams", output, "--frames", "1"],
                                capture_output=True, timeout=TIMEOUT)
        require(result.returncode == 1 and b"the SDP must describe one" in result.stderr,
                f"missing value on {attribute}: exit {result.returncode}, {result.stderr!r}")
        require(not output.exists(), "receiver opened output for invalid SDP")

    sdp.write_text(unicast)
    result = subprocess.run([receiver, sdp, "--codestreams", output, "--interface", HOST,
                             "--frames", "1", "--idle-timeout-ms", "100"],
                            capture_output=True, timeout=TIMEOUT)
    require(result.returncode == 1 and b"needs a multicast SDP" in result.stderr,
            f"--interface on unicast: exit {result.returncode}, {result.stderr!r}")

    group = "239.255.0.1"
    multicast = subprocess.check_output(
        [sender, "--to", f"{group}:{port}", "--interface", HOST, "--sdp-only"],
        timeout=TIMEOUT).decode()
    filter_line = f"a=source-filter: incl IN IP4 {group} {HOST}"
    require(filter_line in multicast, multicast)
    cases = {
        "exclusive filter": multicast.replace(filter_line, filter_line.replace("incl", "excl")),
        "two sources": multicast.replace(filter_line, filter_line + " 127.0.0.2"),
        "second video stream": multicast + "m=video 5006 RTP/AVP 96\r\n",
        "IPv6 media": unicast + "c=IN IP6 ::1\r\n",
        "host name": unicast.replace(f"c=IN IP4 {HOST}", "c=IN IP4 localhost"),
    }
    unsupported = {
        "slice mode": unicast.replace("packetmode=0", "packetmode=1"),
        "interlaced": unicast.replace("depth=10", "interlace;depth=10"),
    }
    for name, text in (cases | unsupported).items():
        message = b"takes progressive video" if name in unsupported else b"the SDP must describe one"
        require(text not in (unicast, multicast), f"{name}: SDP unchanged")
        sdp.write_text(text)
        result = subprocess.run([receiver, sdp, "--codestreams", output, "--frames", "1",
                                 "--idle-timeout-ms", "100"], capture_output=True, timeout=TIMEOUT)
        require(result.returncode == 1 and message in result.stderr,
                f"{name}: exit {result.returncode}, {result.stderr!r}")
        require(not output.exists(), f"{name}: receiver opened output for invalid SDP")


def media_lines(sdp):
    lines = sdp.read_text().splitlines()
    return lines[next(i for i, line in enumerate(lines) if line.startswith("m=")):]


def wire(sender, temporary):
    _, _, _, frames = capture(sender, temporary)
    prev_sequence = None
    prev_timestamp = None
    stream_ssrc = None
    for frame in frames:
        require(len(frame) == 16, "unexpected number of packets in the baseline format")
        frame_timestamp = struct.unpack_from("!I", frame[0], 4)[0]
        for i, packet in enumerate(frame):
            version, marker_pt, sequence, timestamp, ssrc = struct.unpack_from("!BBHII", packet)
            require(version == 0x80 and (marker_pt & 0x7f) == 96, "unexpected RTP header")
            require(bool(marker_pt & 0x80) == (i == len(frame) - 1), "misplaced RTP marker")
            require(timestamp == frame_timestamp, "timestamp changed within a frame")
            require(prev_sequence is None or sequence == (prev_sequence + 1) % 65536,
                    "noncontiguous RTP sequence numbers")
            require(stream_ssrc is None or ssrc == stream_ssrc, "SSRC changed")
            prev_sequence, stream_ssrc = sequence, ssrc
        require(prev_timestamp is None or (frame_timestamp - prev_timestamp) % (1 << 32) == 1800,
                "wrong RTP timestamp step at 50 fps")
        prev_timestamp = frame_timestamp


def unreachable(sender):
    port, = available_ports(1)
    result = subprocess.run([sender, "--to", f"{HOST}:{port}", *SMALL, "--frames", "5"],
                            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=TIMEOUT)
    require(result.returncode == 0, f"sender stopped without a receiver: {result.stderr!r}")


def addresses(sender):
    port, = available_ports(1)
    sdp_only = ["--interface", HOST, "--sdp-only"]
    # RFC 5771 sections 4 and 5: the control blocks right below an accepted group.
    for destination, extra, accepted in (("224.0.0.5", sdp_only, False),
                                         ("224.0.1.255", sdp_only, False),
                                         ("224.0.2.0", sdp_only, True),
                                         ("239.255.255.255", sdp_only, True),
                                         (HOST, ["--ttl", "4", "--sdp-only"], False),
                                         (HOST, sdp_only, False)):
        result = subprocess.run([sender, "--to", f"{destination}:{port}", *extra],
                                capture_output=True, timeout=TIMEOUT)
        require((result.returncode == 0) == accepted,
                f"{destination} {extra}: exit {result.returncode}, {result.stderr!r}")


def pacing(sender):
    # The packets of a frame fill its 20 ms. The median ignores frames that a busy host delays.
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind((HOST, 0))
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 21)
        sock.settimeout(TIMEOUT)
        port = sock.getsockname()[1]
        with subprocess.Popen([sender, "--to", f"{HOST}:{port}", *HD, "--frames", "25"],
                              stdout=subprocess.DEVNULL) as proc:
            spans = []
            first = None
            while len(spans) < 20:  # Leaves room for lost packets.
                marker = sock.recv(65536)[1] & 0x80
                now = time.monotonic()
                first = first or now
                if marker:
                    spans.append(now - first)
                    first = None
            require(proc.wait(timeout=TIMEOUT) == 0, "sender failed")
        median = sorted(spans)[len(spans) // 2]
        require(0.017 < median < 0.023, f"a frame took {1000 * median:.1f} ms to send")

    # After a stall, the backlog does not follow as a burst.
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind((HOST, 0))
        sock.settimeout(TIMEOUT)
        port = sock.getsockname()[1]
        with subprocess.Popen([sender, "--to", f"{HOST}:{port}", *SMALL, "--frames", "8"],
                              stdout=subprocess.DEVNULL) as proc:
            try:
                sock.recv(65536)
                proc.send_signal(signal.SIGSTOP)
                _, status = os.waitpid(proc.pid, os.WUNTRACED)
                require(os.WIFSTOPPED(status), "sender did not stop mid-stream")
                while select.select([sock], [], [], 0)[0]:
                    sock.recv(65536)
                time.sleep(0.075)
                proc.send_signal(signal.SIGCONT)
                sock.recv(65536)
                start = time.monotonic_ns()
                for _ in range(8):
                    sock.recv(65536)
                require(time.monotonic_ns() - start >= 4_000_000, "sender burst after a missed deadline")
                require(proc.wait(timeout=TIMEOUT) == 0, "sender failed after resume")
            finally:
                if proc.poll() is None:
                    proc.kill()


def available_ports(count):
    with ExitStack() as stack:
        sockets = [stack.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
                   for _ in range(count)]
        for sock in sockets:
            sock.bind((HOST, 0))
        return [sock.getsockname()[1] for sock in sockets]


def gstreamer(receiver, temporary):
    ports = available_ports(2)
    descriptions = [temporary / f"gst-{i}.sdp" for i in range(len(ports))]
    for port, path in zip(ports, descriptions):
        path.write_text(
            "v=0\no=- 1 0 IN IP4 127.0.0.1\ns=GStreamer JPEG XS\n"
            "c=IN IP4 127.0.0.2\nt=0 0\n"
            f"m=video {port} RTP/AVP 97\nc=IN IP4 {HOST}\na=rtpmap:97 JXSV/90000\n"
            "a=fmtp:97 packetmode=0; width=320; height=180; depth=10; "
            "sampling=YCbCr-4:2:2; exactframerate=50\n",
            encoding="ascii",
        )

    reference = temporary / "gst-encoded.jxs"
    reference_yuv = temporary / "gst-decoded.yuv"
    codestream = temporary / "receiver.jxs"
    yuv = temporary / "receiver.yuv"
    with receive(receiver, descriptions[0], "--codestreams", codestream, FRAME_COUNT) as xs, \
         receive(receiver, descriptions[1], "--output", yuv, FRAME_COUNT) as raw:
        subprocess.run(
            ["gst-launch-1.0", "-q", "videotestsrc", f"num-buffers={FRAME_COUNT}", "pattern=ball",
             "!", "video/x-raw,format=I422_10LE,width=320,height=180,framerate=50/1,colorimetry=bt709",
             "!", "svtjpegxsenc", "!", "tee", "name=encoded",
             "encoded.", "!", "queue", "!", "filesink", f"location={reference}",
             "encoded.", "!", "queue", "!", "svtjpegxsdec", "!", "filesink", f"location={reference_yuv}",
             "encoded.", "!", "queue", "!", "rtpjxsvpay", "pt=97", "!", "multiudpsink",
             f"clients={HOST}:{ports[0]},{HOST}:{ports[1]}"],
            check=True, timeout=TIMEOUT,
        )
        finish(xs)
        finish(raw)
    require(codestream.read_bytes() == b"".join(distinct_frames(reference.read_bytes())),
            "GStreamer codestream differs")
    expected_yuv = reference_yuv.read_bytes()
    require(len(expected_yuv) == FRAME_COUNT * 320 * 180 * 4, "unexpected GStreamer YUV layout")
    require(yuv.read_bytes() == expected_yuv, "GStreamer YUV differs")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("case", choices=("local", "reorder", "loss", "window", "capture-failure",
                                        "size", "sdp", "multicast", "wire", "addresses",
                                        "unreachable", "pacing", "rate", "raw-hd", "uhd",
                                        "gstreamer"))
    parser.add_argument("sender")
    parser.add_argument("receiver")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="jxs-rx-") as directory:
        temporary = Path(directory)
        if args.case == "gstreamer":
            gstreamer(args.receiver, temporary)
        elif args.case == "local":
            local(args.sender, args.receiver, temporary)
        elif args.case == "window":
            window(args.sender, args.receiver, temporary)
        elif args.case == "capture-failure":
            capture_failure(args.sender, args.receiver, temporary)
        elif args.case == "size":
            size(args.sender, args.receiver, temporary)
        elif args.case == "unreachable":
            unreachable(args.sender)
        elif args.case == "sdp":
            invalid_sdp(args.sender, args.receiver, temporary)
        elif args.case == "multicast":
            multicast(args.sender, args.receiver, temporary)
        elif args.case == "wire":
            wire(args.sender, temporary)
        elif args.case == "addresses":
            addresses(args.sender)
        elif args.case == "pacing":
            pacing(args.sender)
        elif args.case == "rate":
            rate(args.sender, args.receiver, temporary)
        elif args.case == "uhd":
            uhd(args.sender, args.receiver, temporary)
        elif args.case == "raw-hd":
            raw_hd(args.sender, args.receiver, temporary)
        else:
            replay(args.case, args.sender, args.receiver, temporary)
