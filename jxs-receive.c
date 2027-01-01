/* Receives JPEG XS over RTP and decodes it. main, at the end, runs these steps:
 *
 * 1. read_sdp learns the address and the format. libjxsv reads the a=fmtp line.
 * 2. open_socket binds the address and joins the group if it is multicast.
 * 3. receive_stream repeats, for every datagram:
 *    - rtp_packet_parse reads the RTP header (librtp).
 *    - queue_packet puts the packets back in order.
 *    - consume_packet reassembles the codestream (libjxsv) and passes it to the writer.
 * 4. write_frames, on its own thread, decodes the codestreams (SVT-JPEG-XS) and writes them. */

#include <SvtJpegxsDec.h>
#include <jxsv/jxsv.h>
#include <rtp/rtp.h>

#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum
{
    /* A packet this many places ahead ends the wait for a missing one. At 180p50 that is 80 ms, or
     * four frames, which is what the writer can queue. */
    WINDOW = 64,
    QUIET_MS = 100, /* After this long without a packet, the missing ones are lost. */
    DEFAULT_IDLE_TIMEOUT_MS = 5000,
    MAX_PAYLOAD = 9000,
    MAX_PACKETS = 8192,
    MAX_PICTURE = 8 * 1024 * 1024,
    /* 25 ms of 2160p50. macOS refuses more than about 7 MiB. */
    SOCKET_BUFFER = 4 * 1024 * 1024,
    FRAME_BUFFERS = 4,
    MAX_THREADS = 8,
};

typedef struct receiver_options
{
    const char *sdp_path;
    const char *output_path;
    int codestreams;          /* Write codestreams instead of decoded frames. */
    unsigned long limit;      /* Frames to receive, or 0 to run until interrupted. */
    unsigned long timeout_ms; /* How long to wait for the next frame. */
    int interface_given;
    struct in_addr interface;
} receiver_options;

static int parse_unsigned(const char *text, unsigned long max, unsigned long *value)
{
    if (*text == '\0' || text[strspn(text, "0123456789")] != '\0')
        return 0;
    errno = 0;
    *value = strtoul(text, NULL, 10);
    return errno == 0 && *value > 0 && *value <= max;
}

static int parse_options(int argc, char **argv, receiver_options *options)
{
    if (argc < 2 || argc % 2 != 0)
        return 0;
    options->sdp_path = argv[1];
    for (int i = 2; i < argc; i += 2)
    {
        const char *name = argv[i], *value = argv[i + 1];
        int valid = 1;
        if (strcmp(name, "--output") == 0 || strcmp(name, "--codestreams") == 0)
        {
            valid = options->output_path == NULL;
            options->output_path = value;
            options->codestreams = strcmp(name, "--codestreams") == 0;
        }
        else if (strcmp(name, "--frames") == 0)
            valid = parse_unsigned(value, UINT32_MAX, &options->limit);
        else if (strcmp(name, "--idle-timeout-ms") == 0)
            valid = parse_unsigned(value, INT32_MAX, &options->timeout_ms);
        else if (strcmp(name, "--interface") == 0)
        {
            valid = inet_pton(AF_INET, value, &options->interface) == 1;
            options->interface_given = 1;
        }
        else
            valid = 0;
        if (!valid)
            return 0;
    }
    if (options->output_path == NULL || (options->timeout_ms != 0 && options->limit == 0))
        return 0;
    if (options->timeout_ms == 0)
        options->timeout_ms = DEFAULT_IDLE_TIMEOUT_MS;
    return 1;
}

typedef struct session
{
    struct sockaddr_in address;
    int multicast;
    int filtered; /* Accept packets from source only. */
    struct in_addr source;
    unsigned payload_type;
    jxsv_media_parameters parameters;
} session;

/* Reads the lines this program needs. A media-level line follows the session-level one it
 * overrides, so the last one counts. */
static int read_sdp(FILE *file, session *s)
{
    int video = 0, rtpmap = 0, fmtp = 0;
    char line[4096], address[INET_ADDRSTRLEN];
    s->address.sin_family = AF_INET;
    while (fgets(line, sizeof(line), file) != NULL)
    {
        line[strcspn(line, "\r\n")] = '\0';
        unsigned port, payload_type;
        int end = 0;
        if (strncmp(line, "m=", 2) == 0)
        {
            if (video || sscanf(line, "m=video %5u RTP/AVP %3u", &port, &s->payload_type) != 2 ||
                port == 0 || port > UINT16_MAX)
                return 0;
            s->address.sin_port = htons((uint16_t)port);
            video = 1;
        }
        else if (strncmp(line, "c=", 2) == 0)
        {
            if (sscanf(line, "c=IN IP4 %15[0-9.]", address) != 1 ||
                inet_pton(AF_INET, address, &s->address.sin_addr) != 1)
                return 0;
        }
        else if (strncmp(line, "a=source-filter:", 16) == 0)
        {
            /* One accepted source. An excluded one, or a list, would need more than the join and
             * the comparison in receive_stream. */
            if (sscanf(line, "a=source-filter: incl IN IP4 %*s %15s %n", address, &end) != 1 ||
                line[end] != '\0' || inet_pton(AF_INET, address, &s->source) != 1)
                return 0;
            s->filtered = 1;
        }
        else if (sscanf(line, "a=rtpmap:%3u %n", &payload_type, &end) == 1 &&
                 payload_type == s->payload_type)
            rtpmap = strcasecmp(line + end, "jxsv/90000") == 0;
        else if (sscanf(line, "a=fmtp:%3u %n", &payload_type, &end) == 1 &&
                 payload_type == s->payload_type)
        {
            const char *text = line + end;
            jxsv_media_fault fault;
            if (jxsv_media_parameters_parse(text, strlen(text), &s->parameters, &fault) !=
                JXSV_STATUS_OK)
            {
                fprintf(stderr, "invalid a=fmtp near '%.*s'\n", (int)fault.size,
                        text + fault.offset);
                return 0;
            }
            fmtp = 1;
        }
    }
    uint32_t to = ntohl(s->address.sin_addr.s_addr);
    s->multicast = (to >> 28u) == 0xeu;
    return video && rtpmap && fmtp && to != INADDR_ANY;
}

/* Returns a bound UDP socket, or -1. */
static int open_socket(const session *s, struct in_addr interface)
{
    int udp = socket(AF_INET, SOCK_DGRAM, 0);
    if (udp < 0 || bind(udp, (const struct sockaddr *)&s->address, sizeof(s->address)) < 0)
        goto failed;
    if (s->multicast && s->filtered)
    {
        /* IGMPv3 asks the network for this sender alone. */
        struct ip_mreq_source group = {.imr_multiaddr = s->address.sin_addr,
                                       .imr_sourceaddr = s->source,
                                       .imr_interface = interface};
        if (setsockopt(udp, IPPROTO_IP, IP_ADD_SOURCE_MEMBERSHIP, &group, sizeof(group)) < 0)
            goto failed;
    }
    else if (s->multicast)
    {
        struct ip_mreq group = {.imr_multiaddr = s->address.sin_addr, .imr_interface = interface};
        if (setsockopt(udp, IPPROTO_IP, IP_ADD_MEMBERSHIP, &group, sizeof(group)) < 0)
            goto failed;
    }

    int size = SOCKET_BUFFER;
    socklen_t option_size = sizeof(size);
    (void)setsockopt(udp, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
    (void)getsockopt(udp, SOL_SOCKET, SO_RCVBUF, &size, &option_size);
#ifdef __linux__
    size /= 2; /* Linux grants at most net.core.rmem_max, and reports twice what it granted. */
#endif
    if (size < SOCKET_BUFFER)
        fprintf(stderr,
                "the system limits the socket buffer to %d bytes, which loses packets at high bit "
                "rates\n",
                size);
    return udp;

failed:
    perror("open RTP socket");
    if (udp >= 0)
        close(udp);
    return -1;
}

/* Decodes and writes frames on its own thread, so that the receive thread always drains the
 * socket. */
typedef struct frame_writer
{
    FILE *output;
    int codestreams;
    svt_jpeg_xs_decoder_api_t decoder;
    int decoder_open;
    svt_jpeg_xs_image_buffer_t image;
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    int finished, failed;
    unsigned first, count; /* The queued frames: count of them, oldest at first. */
    size_t sizes[FRAME_BUFFERS];
    uint8_t frames[FRAME_BUFFERS][MAX_PICTURE];
} frame_writer;

/* The decoder takes its format from the first codestream. */
static int open_decoder(frame_writer *w, const uint8_t *codestream, size_t size)
{
    w->decoder.use_cpu_flags = CPU_FLAGS_ALL;
    /* The default of one coding thread is too slow for 2160p50. */
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    w->decoder.threads_num = cores < 1 ? 1u : cores < MAX_THREADS ? (uint32_t)cores : MAX_THREADS;
    svt_jpeg_xs_image_config_t image;
    SvtJxsErrorType_t err = svt_jpeg_xs_decoder_init(
        SVT_JPEGXS_API_VER_MAJOR, SVT_JPEGXS_API_VER_MINOR, &w->decoder, codestream, size, &image);
    if (err != SvtJxsErrorNone)
    {
        fprintf(stderr, "cannot initialize SVT-JPEG-XS decoder (0x%x)\n", (unsigned)err);
        return 0;
    }
    w->decoder_open = 1;
    if (image.format != COLOUR_FORMAT_PLANAR_YUV422 || image.components_num != 3 ||
        image.bit_depth != 10)
    {
        fprintf(stderr, "YUV output requires 10-bit 4:2:2\n");
        return 0;
    }
    for (size_t plane = 0; plane < 3; ++plane)
    {
        w->image.stride[plane] = image.components[plane].width;
        w->image.alloc_size[plane] = image.components[plane].byte_size;
        if ((w->image.data_yuv[plane] = malloc(image.components[plane].byte_size)) == NULL)
        {
            perror("allocate decoded image");
            return 0;
        }
    }
    return 1;
}

static int write_frame(frame_writer *w, uint8_t *codestream, size_t size)
{
    if (w->codestreams)
    {
        if (fwrite(codestream, 1, size, w->output) == size)
            return 1;
        perror("write codestream");
        return 0;
    }
    if (!w->decoder_open && !open_decoder(w, codestream, size))
        return 0;

    svt_jpeg_xs_frame_t input = {
        .image = w->image,
        .bitstream = {.buffer = codestream,
                      .allocation_size = (uint32_t)size,
                      .used_size = (uint32_t)size},
    };
    svt_jpeg_xs_frame_t decoded;
    SvtJxsErrorType_t err = svt_jpeg_xs_decoder_send_frame(&w->decoder, &input, 1);
    if (err == SvtJxsErrorNone)
        err = svt_jpeg_xs_decoder_get_frame(&w->decoder, &decoded, 1);
    if (err != SvtJxsErrorNone)
    {
        fprintf(stderr, "cannot decode JPEG XS frame (0x%x)\n", (unsigned)err);
        return 0;
    }
    for (size_t plane = 0; plane < 3; ++plane)
        if (fwrite(decoded.image.data_yuv[plane], 1, w->image.alloc_size[plane], w->output) !=
            w->image.alloc_size[plane])
        {
            perror("write decoded frame");
            return 0;
        }
    return 1;
}

static void *write_frames(void *arg)
{
    frame_writer *w = arg;
    /* The main thread handles these. Here they would interrupt a write. */
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &signals, NULL);
    pthread_mutex_lock(&w->mutex);
    for (;;)
    {
        while (w->count == 0 && !w->finished)
            pthread_cond_wait(&w->changed, &w->mutex);
        if (w->count == 0)
            break;
        unsigned slot = w->first;
        pthread_mutex_unlock(&w->mutex);
        int written = write_frame(w, w->frames[slot], w->sizes[slot]);
        pthread_mutex_lock(&w->mutex);
        if (!written)
        {
            w->failed = 1;
            break;
        }
        w->first = (w->first + 1u) % FRAME_BUFFERS;
        --w->count;
    }
    pthread_mutex_unlock(&w->mutex);
    return NULL;
}

/* Returns 1 when the frame is queued, 0 when the writer is too far behind to take it, and -1 when
 * the writer has failed. */
static int queue_frame(frame_writer *w, const jxsv_span *codestream)
{
    pthread_mutex_lock(&w->mutex);
    int failed = w->failed, full = w->count == FRAME_BUFFERS;
    unsigned slot = (w->first + w->count) % FRAME_BUFFERS;
    pthread_mutex_unlock(&w->mutex);
    if (failed)
        return -1;
    if (full)
        return 0;
    /* The writer does not touch this slot until count includes it. */
    memcpy(w->frames[slot], codestream->data, codestream->size);
    w->sizes[slot] = codestream->size;
    pthread_mutex_lock(&w->mutex);
    ++w->count;
    pthread_cond_signal(&w->changed);
    pthread_mutex_unlock(&w->mutex);
    return 1;
}

typedef struct queued_packet
{
    size_t size; /* Zero while the packet is missing. */
    uint32_t timestamp;
    uint8_t marker;
    uint8_t payload[MAX_PAYLOAD];
} queued_packet;

typedef struct receiver
{
    const session *session;
    jxsv_stream_config config;
    jxsv_depacketizer depacketizer;
    jxsv_fragment fragments[MAX_PACKETS];
    uint8_t picture[MAX_PICTURE];
    uint16_t width, height; /* From the first frame. */
    uint16_t next;          /* The next sequence number for the depacketizer. */
    unsigned queued;
    queued_packet window[WINDOW];
    frame_writer writer;
    int failed;
    uint64_t limit;
    uint64_t frames, missing, duplicates, late, rejected, dropped;
} receiver;

static int open_depacketizer(receiver *r)
{
    const jxsv_media_parameters *sdp = &r->session->parameters;
    r->config = (jxsv_stream_config){
        .transmission_mode = JXSV_TRANSMISSION_SEQUENTIAL,
        .packetization_mode = JXSV_PACKETIZATION_CODESTREAM,
        .scan_mode = JXSV_SCAN_PROGRESSIVE,
        .width = sdp->width, /* Both 0 if the SDP leaves them out. */
        .height = sdp->height,
    };
    uint32_t mismatches;
    if (jxsv_media_parameters_compare(sdp, &r->config, NULL, &mismatches) != JXSV_STATUS_OK)
    {
        fprintf(stderr, "this receiver takes progressive video in sequential codestream mode\n");
        return 0;
    }
    return jxsv_depacketizer_init(&r->depacketizer, &r->config, r->fragments, MAX_PACKETS,
                                  r->picture, sizeof(r->picture), NULL, 0) == JXSV_STATUS_OK;
}

/* Where the SDP and the stream disagree, the stream is right (RFC 9134 section 8.1). */
static void report_sdp_mismatches(const receiver *r, const jxsv_depacketizer_result *frame)
{
    jxsv_stream_config received = r->config;
    received.width = frame->codestream_header.width;
    received.height = frame->codestream_header.height;
    uint32_t mismatches, parameter;
    const char *name;
    if (jxsv_media_parameters_compare(&r->session->parameters, &received, &frame->metadata,
                                      &mismatches) != JXSV_STATUS_METADATA_MISMATCH)
        return;
    for (size_t i = 0; jxsv_media_parameter_name(i, &name, &parameter) == JXSV_STATUS_OK; ++i)
        if ((mismatches & parameter) != 0)
            fprintf(stderr, "the stream has another %s than the SDP\n", name);
}

static void deliver_frame(receiver *r, const jxsv_depacketizer_result *frame)
{
    const jxsv_codestream_header *header = &frame->codestream_header;
    if (r->width == 0 && frame->codestream_status == JXSV_STATUS_OK)
    {
        r->width = header->width;
        r->height = header->height;
        report_sdp_mismatches(r, frame);
    }
    /* The decoder and the output file hold one size. */
    if (frame->codestream_status != JXSV_STATUS_OK || header->width != r->width ||
        header->height != r->height)
    {
        ++r->rejected;
        return;
    }
    int queued = queue_frame(&r->writer, &frame->codestream);
    if (queued < 0)
        r->failed = 1;
    else if (queued == 0)
        ++r->dropped;
    else
        ++r->frames;
}

/* Passes the next packet in sequence to libjxsv, or skips it if it is missing. */
static void consume_packet(receiver *r)
{
    uint16_t sequence_number = r->next++;
    queued_packet *p = &r->window[sequence_number % WINDOW];
    if (p->size == 0)
    {
        ++r->missing;
        return;
    }
    const jxsv_depacketizer_packet packet = {p->payload, p->size, sequence_number, p->timestamp,
                                             p->marker};
    p->size = 0;
    --r->queued;
    jxsv_depacketizer_result result;
    switch (jxsv_depacketizer_push(&r->depacketizer, &packet, &result))
    {
    case JXSV_STATUS_COMPLETE:
        if (r->frames != r->limit)
            deliver_frame(r, &result);
        break;
    case JXSV_STATUS_IN_PROGRESS:
    case JXSV_STATUS_IGNORED_PACKET:
        break;
    default:
        ++r->rejected;
    }
    /* After a loss, libjxsv drops the damaged frame and resumes at the next one by itself. The
     * missing packets are counted above, so only frames that break off without a gap count here. */
    if (result.incident == JXSV_STATUS_DISCONTINUITY)
        ++r->rejected;
}

static void queue_packet(receiver *r, const rtp_packet_view *packet)
{
    uint16_t ahead = (uint16_t)(packet->sequence_number - r->next);
    if (ahead >= 0x8000u)
    {
        ++r->late;
        return;
    }
    /* A packet beyond the window ends the wait for the ones it pushes out. */
    for (; ahead >= WINDOW; --ahead)
        consume_packet(r);

    queued_packet *p = &r->window[packet->sequence_number % WINDOW];
    if (p->size != 0)
    {
        ++r->duplicates;
        return;
    }
    p->size = packet->payload_size;
    p->timestamp = packet->timestamp;
    p->marker = packet->marker;
    memcpy(p->payload, packet->payload, packet->payload_size);
    ++r->queued;
    while (r->window[r->next % WINDOW].size != 0)
        consume_packet(r);
}

static volatile sig_atomic_t stop;

static void stop_on_signal(int signal_number)
{
    (void)signal_number;
    stop = 1;
}

/* Gives up on the missing packets, so that the ones behind them are not held back. */
static void flush_window(receiver *r)
{
    while (r->queued != 0 && r->frames != r->limit)
        consume_packet(r);
}

static int64_t monotonic_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void receive_stream(receiver *r, int udp, unsigned long timeout_ms)
{
    const session *s = r->session;
    struct pollfd readable = {.fd = udp, .events = POLLIN};
    int have_source = 0;
    uint32_t ssrc = 0;
    uint64_t frames = 0;
    int64_t last_frame_ms = monotonic_ms();
    while (!stop && !r->failed && r->frames != r->limit)
    {
        int64_t now = monotonic_ms();
        if (r->frames != frames)
        {
            frames = r->frames;
            last_frame_ms = now;
        }
        if (r->limit != UINT64_MAX && now - last_frame_ms >= (int64_t)timeout_ms)
            break;
        int ready = poll(&readable, 1, QUIET_MS);
        if (ready == 0)
            flush_window(r);
        if (ready <= 0)
            continue;

        uint8_t datagram[65536];
        struct sockaddr_in from;
        socklen_t from_size = sizeof(from);
        ssize_t size =
            recvfrom(udp, datagram, sizeof(datagram), 0, (struct sockaddr *)&from, &from_size);
        /* The join does not filter every socket: on macOS loopback, other sources still arrive. */
        if (size < 0 || (s->filtered && from.sin_addr.s_addr != s->source.s_addr))
            continue;
        rtp_packet_view packet;
        if (rtp_packet_parse(datagram, (size_t)size, &packet) != RTP_STATUS_OK ||
            packet.payload_type != s->payload_type || packet.payload_size == 0 ||
            packet.payload_size > MAX_PAYLOAD)
            continue;
        if (!have_source)
        {
            have_source = 1;
            ssrc = packet.ssrc;
            r->next = packet.sequence_number;
        }
        if (packet.ssrc == ssrc)
            queue_packet(r, &packet);
    }
    flush_window(r);
}

int main(int argc, char **argv)
{
    receiver_options options = {0};
    if (!parse_options(argc, argv, &options))
    {
        fprintf(stderr,
                "usage: %s STREAM.sdp (--output FILE | --codestreams FILE) "
                "[--frames N [--idle-timeout-ms N]] [--interface IPV4]\n",
                argv[0]);
        return EXIT_FAILURE;
    }

    session s = {0};
    FILE *sdp = fopen(options.sdp_path, "r");
    if (sdp == NULL)
    {
        perror(options.sdp_path);
        return EXIT_FAILURE;
    }
    int valid = read_sdp(sdp, &s);
    fclose(sdp);
    if (!valid)
    {
        fprintf(stderr, "the SDP must describe one JPEG XS video stream over IPv4\n");
        return EXIT_FAILURE;
    }
    if (options.interface_given && !s.multicast)
    {
        fprintf(stderr, "--interface needs a multicast SDP\n");
        return EXIT_FAILURE;
    }

    static receiver r;
    r.session = &s;
    r.limit = options.limit != 0 ? options.limit : UINT64_MAX;
    if (!open_depacketizer(&r))
        return EXIT_FAILURE;
    int udp = open_socket(&s, options.interface);
    if (udp < 0)
        return EXIT_FAILURE;

    frame_writer *w = &r.writer;
    w->codestreams = options.codestreams;
    w->output = fopen(options.output_path, "wb");
    if (w->output == NULL)
    {
        perror(options.output_path);
        return EXIT_FAILURE;
    }
    pthread_t thread;
    pthread_mutex_init(&w->mutex, NULL);
    pthread_cond_init(&w->changed, NULL);
    if (pthread_create(&thread, NULL, write_frames, w) != 0)
    {
        fprintf(stderr, "cannot start the writer thread\n");
        return EXIT_FAILURE;
    }

    struct sigaction action = {.sa_handler = stop_on_signal};
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    fprintf(stderr, "listening on UDP port %u\n", (unsigned)ntohs(s.address.sin_port));
    receive_stream(&r, udp, options.timeout_ms);
    close(udp);

    /* The writer empties its queue before it ends. */
    pthread_mutex_lock(&w->mutex);
    w->finished = 1;
    pthread_cond_signal(&w->changed);
    pthread_mutex_unlock(&w->mutex);
    pthread_join(thread, NULL);
    if (w->decoder_open)
        svt_jpeg_xs_decoder_close(&w->decoder);
    for (size_t plane = 0; plane < 3; ++plane)
        free(w->image.data_yuv[plane]);
    int status = w->failed ? EXIT_FAILURE : EXIT_SUCCESS;
    if (fclose(w->output) != 0)
    {
        perror(options.output_path);
        status = EXIT_FAILURE;
    }

    if (options.limit != 0 && r.frames != r.limit)
    {
        fprintf(stderr, "incomplete capture: received %" PRIu64 " of %" PRIu64 " frames\n",
                r.frames, r.limit);
        status = EXIT_FAILURE;
    }
    fprintf(stderr,
            "frames=%" PRIu64 " missing=%" PRIu64 " duplicates=%" PRIu64 " late=%" PRIu64
            " rejected=%" PRIu64 " dropped=%" PRIu64 "\n",
            r.frames, r.missing, r.duplicates, r.late, r.rejected, r.dropped);
    return status;
}
