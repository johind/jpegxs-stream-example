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
    WINDOW = 256,
    REORDER_MS = 20,
    DEFAULT_IDLE_TIMEOUT_MS = 5000,
    MAX_PAYLOAD = 9000,
    MAX_PACKETS = 8192,
    MAX_PICTURE = 8 * 1024 * 1024,
    /* 25 ms of 2160p50. macOS refuses more than about 7 MiB. */
    SOCKET_BUFFER = 4 * 1024 * 1024,
    FRAME_BUFFERS = 4,
    MAX_THREADS = 8,
};

typedef struct session
{
    struct sockaddr_in address;
    /* An a=source-filter line: one sender, for one destination or any (INADDR_ANY). */
    int filtered;
    struct in_addr source, filter_destination;
    uint8_t payload_type;
    jxsv_media_parameters media;
} session;

static int parse_unsigned(const char *text, unsigned long min, unsigned long max,
                          unsigned long *value)
{
    if (text == NULL || *text == '\0' || text[strspn(text, "0123456789")] != '\0')
        return 0;
    errno = 0;
    *value = strtoul(text, NULL, 10);
    return errno == 0 && *value >= min && *value <= max;
}

static int read_jxsv_sdp(FILE *file, session *s)
{
    int video = 0, rtpmap = 0, fmtp = 0;
    int connection[2] = {0}, filter[2] = {0};
    char line[4096];
    unsigned long line_number = 0;
    while (fgets(line, sizeof(line), file) != NULL)
    {
        ++line_number;
        size_t len = strlen(line);
        if (len == sizeof(line) - 1u && line[len - 1u] != '\n')
            return 0;
        line[strcspn(line, "\r\n")] = '\0';
        if (strncmp(line, "m=", 2) == 0)
        {
            unsigned long port, pt;
            char *rest;
            char *kind = strtok_r(line + 2, " \t", &rest);
            char *port_text = strtok_r(NULL, " \t", &rest);
            char *transport = strtok_r(NULL, " \t", &rest);
            char *payload = strtok_r(NULL, " \t", &rest);
            if (video || kind == NULL || strcmp(kind, "video") != 0 ||
                !parse_unsigned(port_text, 1, UINT16_MAX, &port) || transport == NULL ||
                strcmp(transport, "RTP/AVP") != 0 || !parse_unsigned(payload, 96, 127, &pt) ||
                strtok_r(NULL, " \t", &rest) != NULL)
                return 0;
            video = 1;
            s->address.sin_port = htons((uint16_t)port);
            s->payload_type = (uint8_t)pt;
        }
        else if (strncmp(line, "c=", 2) == 0)
        {
            char *rest;
            char *net = strtok_r(line + 2, " \t", &rest);
            char *family = strtok_r(NULL, " \t", &rest);
            char *address = strtok_r(NULL, " \t", &rest);
            /* A multicast address carries a TTL (RFC 8866 §5.7). This receiver takes one
             * address, not a range. */
            char *ttl = address == NULL ? NULL : strchr(address, '/');
            if (ttl != NULL)
                *ttl++ = '\0';
            unsigned long hops;
            if (connection[video] || net == NULL || strcmp(net, "IN") != 0 || family == NULL ||
                strcmp(family, "IP4") != 0 || address == NULL ||
                inet_pton(AF_INET, address, &s->address.sin_addr) != 1 ||
                (ttl != NULL && ((ntohl(s->address.sin_addr.s_addr) >> 28u) != 0xeu ||
                                 !parse_unsigned(ttl, 0, UINT8_MAX, &hops))) ||
                strtok_r(NULL, " \t", &rest) != NULL)
                return 0;
            connection[video] = 1;
        }
        else if (strncmp(line, "a=source-filter:", 16) == 0)
        {
            char *rest;
            char *mode = strtok_r(line + 16, " \t", &rest);
            char *net = strtok_r(NULL, " \t", &rest);
            char *family = strtok_r(NULL, " \t", &rest);
            char *destination = strtok_r(NULL, " \t", &rest);
            char *source = strtok_r(NULL, " \t", &rest);
            struct in_addr to = {htonl(INADDR_ANY)}, from;
            if (filter[video] || mode == NULL || strcmp(mode, "incl") != 0 || net == NULL ||
                strcmp(net, "IN") != 0 || family == NULL || strcmp(family, "IP4") != 0 ||
                destination == NULL ||
                (strcmp(destination, "*") != 0 && inet_pton(AF_INET, destination, &to) != 1) ||
                source == NULL || inet_pton(AF_INET, source, &from) != 1 ||
                strtok_r(NULL, " \t", &rest) != NULL)
                return 0;
            /* A media-level filter replaces the session-level one (RFC 4570 §3.1). */
            filter[video] = 1;
            s->filtered = 1;
            s->filter_destination = to;
            s->source = from;
        }
        else if (video && (strncmp(line, "a=rtpmap:", 9) == 0 || strncmp(line, "a=fmtp:", 7) == 0))
        {
            const int mapping = line[2] == 'r';
            char *rest;
            char *payload = strtok_r(strchr(line, ':') + 1, " \t", &rest);
            unsigned long pt;
            if (!parse_unsigned(payload, 0, 127, &pt))
                return 0;
            if (pt != s->payload_type)
                continue;
            if (rest == NULL)
                return 0;
            rest += strspn(rest, " \t");
            size_t tail = strlen(rest);
            while (tail > 0 && (rest[tail - 1u] == ' ' || rest[tail - 1u] == '\t'))
                rest[--tail] = '\0';
            if (tail == 0)
                return 0;
            if (mapping)
            {
                if (rtpmap || strcasecmp(rest, "jxsv/90000") != 0)
                    return 0;
                rtpmap = 1;
            }
            else
            {
                if (fmtp)
                    return 0;
                jxsv_media_fault fault;
                if (jxsv_media_parameters_parse(rest, tail, &s->media, &fault) != JXSV_STATUS_OK)
                {
                    fprintf(stderr, "SDP line %lu: invalid fmtp (reason %d) near '%.*s'\n",
                            line_number, (int)fault.reason, (int)fault.size, rest + fault.offset);
                    return 0;
                }
                fmtp = 1;
            }
        }
    }
    if (fmtp && (s->media.width == 0 || s->media.height == 0))
        fprintf(stderr, "SDP fmtp must specify width and height for this receiver\n");
    uint32_t ip = ntohl(s->address.sin_addr.s_addr);
    return !ferror(file) && video && rtpmap && fmtp && ip != INADDR_ANY && ip != INADDR_BROADCAST &&
           (!s->filtered || s->filter_destination.s_addr == htonl(INADDR_ANY) ||
            s->filter_destination.s_addr == s->address.sin_addr.s_addr) &&
           s->media.width != 0 && s->media.height != 0 &&
           s->media.packetmode == JXSV_PACKETIZATION_CODESTREAM &&
           ((s->media.present & JXSV_MEDIA_TRANSMODE) == 0 ||
            s->media.transmode == JXSV_TRANSMISSION_SEQUENTIAL) &&
           (s->media.present & (JXSV_MEDIA_INTERLACE | JXSV_MEDIA_SEGMENTED)) == 0;
}

typedef struct queued_packet
{
    int64_t arrived_ms;
    size_t size;
    uint32_t timestamp;
    uint8_t marker;
    uint8_t bytes[MAX_PAYLOAD];
} queued_packet;

/* Decodes and writes frames on its own thread, so that the receive thread always drains the
 * socket. */
typedef struct frame_writer
{
    svt_jpeg_xs_decoder_api_t decoder;
    svt_jpeg_xs_image_buffer_t image;
    int decoder_open;
    const char *path;
    FILE *output;
    int codestreams;
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    int finished, failed;
    unsigned first, count; /* The queued frames: count of them, oldest at first. */
    size_t sizes[FRAME_BUFFERS];
    uint8_t frames[FRAME_BUFFERS][MAX_PICTURE];
} frame_writer;

typedef struct receiver
{
    jxsv_depacketizer depacketizer;
    frame_writer writer;
    uint64_t limit, frames, missing, duplicates, late, rejected, dropped;
    uint16_t next;
    unsigned queued;
    queued_packet window[WINDOW];
} receiver;

static int write_frame(frame_writer *w, uint8_t *codestream, size_t size)
{
    if (w->codestreams)
    {
        if (fwrite(codestream, 1, size, w->output) != size)
            goto write_failed;
        return 1;
    }

    if (!w->decoder_open)
    {
        w->decoder.use_cpu_flags = CPU_FLAGS_ALL;
        /* The default of one coding thread is too slow for 2160p50. */
        long cores = sysconf(_SC_NPROCESSORS_ONLN);
        w->decoder.threads_num = cores < 1             ? 1u
                                 : cores < MAX_THREADS ? (uint32_t)cores
                                                       : MAX_THREADS;
        svt_jpeg_xs_image_config_t image;
        SvtJxsErrorType_t err =
            svt_jpeg_xs_decoder_init(SVT_JPEGXS_API_VER_MAJOR, SVT_JPEGXS_API_VER_MINOR,
                                     &w->decoder, codestream, size, &image);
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
        for (unsigned i = 0; i < 3; ++i)
        {
            w->image.stride[i] = image.components[i].width;
            w->image.alloc_size[i] = image.components[i].byte_size;
            w->image.data_yuv[i] = malloc(image.components[i].byte_size);
            if (w->image.data_yuv[i] == NULL)
            {
                perror("allocate decoded image plane");
                return 0;
            }
        }
    }

    svt_jpeg_xs_frame_t input = {
        .image = w->image,
        .bitstream = {.buffer = codestream,
                      .allocation_size = (uint32_t)size,
                      .used_size = (uint32_t)size},
    };
    svt_jpeg_xs_frame_t output;
    SvtJxsErrorType_t err = svt_jpeg_xs_decoder_send_frame(&w->decoder, &input, 1);
    if (err == SvtJxsErrorNone)
        err = svt_jpeg_xs_decoder_get_frame(&w->decoder, &output, 1);
    if (err != SvtJxsErrorNone)
    {
        fprintf(stderr, "cannot decode JPEG XS frame (0x%x)\n", (unsigned)err);
        return 0;
    }
    for (unsigned i = 0; i < 3; ++i)
        if (fwrite(output.image.data_yuv[i], 1, w->image.alloc_size[i], w->output) !=
            w->image.alloc_size[i])
            goto write_failed;
    return 1;

write_failed:
    perror(w->path);
    return 0;
}

static void *write_frames(void *arg)
{
    frame_writer *w = arg;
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
static int queue_frame(frame_writer *w, const jxsv_codestream_view *codestream)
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

static int consume_packets(receiver *r, unsigned count)
{
    for (unsigned i = 0; i < count && r->frames != r->limit; ++i)
    {
        uint16_t sequence = r->next++;
        queued_packet *p = &r->window[sequence % WINDOW];
        if (p->size == 0)
        {
            ++r->missing;
            continue;
        }
        const jxsv_depacketizer_packet packet = {p->bytes, p->size, sequence, p->timestamp,
                                                 p->marker};
        p->size = 0;
        --r->queued;
        jxsv_depacketizer_result result;
        jxsv_status status = jxsv_depacketizer_push(&r->depacketizer, &packet, &result);
        if (status != JXSV_STATUS_COMPLETE)
        {
            if (status != JXSV_STATUS_IN_PROGRESS && status != JXSV_STATUS_IGNORED_PACKET &&
                status != JXSV_STATUS_DUPLICATE_PACKET && status != JXSV_STATUS_PACKET_LOSS)
                ++r->rejected;
            continue;
        }
        if (!result.frame_complete)
            continue;
        /* A codestream sized unlike the SDP's width and height belongs to another stream. */
        if (result.codestream_status != JXSV_STATUS_OK || result.metadata_mismatches != 0)
        {
            ++r->rejected;
            continue;
        }
        int queued = queue_frame(&r->writer, &result.codestream);
        if (queued < 0)
            return 0;
        if (queued)
            ++r->frames;
        else
            ++r->dropped;
    }
    return 1;
}

static int consume_in_order(receiver *r)
{
    while (r->frames != r->limit && r->window[r->next % WINDOW].size != 0)
        if (!consume_packets(r, 1))
            return 0;
    return 1;
}

static int64_t gap_deadline(const receiver *r)
{
    if (r->queued == 0)
        return INT64_MAX;

    /* The oldest packet still waiting is the first evidence of the current gap. */
    int64_t oldest = INT64_MAX;
    for (unsigned i = 0; i < WINDOW; ++i)
        if (r->window[i].size != 0 && r->window[i].arrived_ms < oldest)
            oldest = r->window[i].arrived_ms;
    return oldest + REORDER_MS;
}

static int queue_packet(receiver *r, const rtp_packet_view *packet, int64_t arrived_ms)
{
    unsigned ahead = (uint16_t)(packet->sequence_number - r->next);
    if (ahead >= 32768u)
    {
        ++r->late;
        return 1;
    }
    if (ahead >= WINDOW)
    {
        unsigned skip = ahead - WINDOW + 1u;
        unsigned buffered = skip < WINDOW ? skip : WINDOW;
        if (!consume_packets(r, buffered))
            return 0;
        if (r->frames == r->limit)
            return 1;
        r->next = (uint16_t)(r->next + skip - buffered);
        r->missing += skip - buffered;
    }

    queued_packet *p = &r->window[packet->sequence_number % WINDOW];
    if (p->size != 0)
    {
        ++r->duplicates;
        return 1;
    }
    p->size = packet->payload_size;
    p->timestamp = packet->timestamp;
    p->marker = packet->marker;
    p->arrived_ms = arrived_ms;
    memcpy(p->bytes, packet->payload, packet->payload_size);
    ++r->queued;
    return consume_in_order(r);
}

static volatile sig_atomic_t stop;

static void stop_on_signal(int signal_number)
{
    (void)signal_number;
    stop = 1;
}

static int64_t monotonic_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return -1;
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

int main(int argc, char **argv)
{
    static receiver r;
    r.limit = UINT64_MAX;
    unsigned long idle_timeout_ms = DEFAULT_IDLE_TIMEOUT_MS;
    int timeout_option = 0;
    struct in_addr interface = {htonl(INADDR_ANY)};
    int interface_option = 0;
    for (int i = 2; i < argc; i += 2)
    {
        if (i + 1 == argc)
            goto usage;
        if (strcmp(argv[i], "--frames") == 0)
        {
            unsigned long frames;
            if (!parse_unsigned(argv[i + 1], 1, UINT32_MAX, &frames))
                goto usage;
            r.limit = frames;
        }
        else if (strcmp(argv[i], "--idle-timeout-ms") == 0)
        {
            if (!parse_unsigned(argv[i + 1], 1, UINT32_MAX, &idle_timeout_ms))
                goto usage;
            timeout_option = 1;
        }
        else if (strcmp(argv[i], "--interface") == 0)
        {
            if (inet_pton(AF_INET, argv[i + 1], &interface) != 1)
                goto usage;
            interface_option = 1;
        }
        else if (r.writer.path == NULL &&
                 (strcmp(argv[i], "--output") == 0 || strcmp(argv[i], "--codestreams") == 0))
        {
            r.writer.path = argv[i + 1];
            r.writer.codestreams = strcmp(argv[i], "--codestreams") == 0;
        }
        else
            goto usage;
    }
    if (r.writer.path == NULL || (timeout_option && r.limit == UINT64_MAX))
        goto usage;

    session s = {.address.sin_family = AF_INET};
    FILE *sdp = fopen(argv[1], "r");
    if (sdp == NULL)
    {
        perror(argv[1]);
        return EXIT_FAILURE;
    }
    int valid = read_jxsv_sdp(sdp, &s);
    fclose(sdp);
    if (!valid)
    {
        fprintf(stderr, "expected one progressive sequential JPEG XS video stream over IPv4\n");
        return EXIT_FAILURE;
    }
    int multicast = (ntohl(s.address.sin_addr.s_addr) >> 28u) == 0xeu;
    if (interface_option && !multicast)
    {
        fprintf(stderr, "--interface needs a multicast SDP\n");
        return EXIT_FAILURE;
    }

    const jxsv_stream_config stream = {.transmission_mode = JXSV_TRANSMISSION_SEQUENTIAL,
                                       .packetization_mode = JXSV_PACKETIZATION_CODESTREAM,
                                       .scan_mode = JXSV_SCAN_PROGRESSIVE,
                                       .maximum_payload_size = MAX_PAYLOAD,
                                       .maximum_picture_size = MAX_PICTURE,
                                       .maximum_packets = MAX_PACKETS,
                                       .width = s.media.width,
                                       .height = s.media.height};
    static jxsv_fragment fragments[MAX_PACKETS];
    static uint8_t picture[MAX_PICTURE];
    if (jxsv_depacketizer_init(&r.depacketizer, &stream, fragments, MAX_PACKETS, picture,
                               sizeof(picture), NULL, 0) != JXSV_STATUS_OK)
    {
        fprintf(stderr, "cannot initialize JPEG XS depacketizer\n");
        return EXIT_FAILURE;
    }

    int udp = socket(AF_INET, SOCK_DGRAM, 0);
    int status = EXIT_FAILURE;
    pthread_mutex_init(&r.writer.mutex, NULL);
    pthread_cond_init(&r.writer.changed, NULL);
    pthread_t writer;
    int writer_started = 0;
    if (udp < 0 || bind(udp, (const struct sockaddr *)&s.address, sizeof(s.address)) < 0)
    {
        perror("bind RTP socket");
        goto done;
    }
    if (multicast)
    {
        /* With a source filter, IGMPv3 asks the network for this sender alone. */
        int joined;
        if (s.filtered)
        {
            struct ip_mreq_source membership = {.imr_multiaddr = s.address.sin_addr,
                                                .imr_sourceaddr = s.source,
                                                .imr_interface = interface};
            joined = setsockopt(udp, IPPROTO_IP, IP_ADD_SOURCE_MEMBERSHIP, &membership,
                                sizeof(membership));
        }
        else
        {
            struct ip_mreq membership = {.imr_multiaddr = s.address.sin_addr,
                                         .imr_interface = interface};
            joined =
                setsockopt(udp, IPPROTO_IP, IP_ADD_MEMBERSHIP, &membership, sizeof(membership));
        }
        if (joined < 0)
        {
            perror("join multicast group");
            goto done;
        }
    }
    /* Linux grants at most net.core.rmem_max. */
    int receive_buffer = SOCKET_BUFFER;
    (void)setsockopt(udp, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer));

    r.writer.output = fopen(r.writer.path, "wb");
    if (r.writer.output == NULL)
    {
        perror(r.writer.path);
        goto done;
    }
    struct sigaction action = {.sa_handler = stop_on_signal};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) < 0 || sigaction(SIGTERM, &action, NULL) < 0)
    {
        perror("sigaction");
        goto done;
    }
    int err = pthread_create(&writer, NULL, write_frames, &r.writer);
    if (err != 0)
    {
        fprintf(stderr, "cannot start writer thread: %s\n", strerror(err));
        goto done;
    }
    writer_started = 1;
    fprintf(stderr, "listening on UDP port %u\n", (unsigned)ntohs(s.address.sin_port));
    socklen_t option_size = sizeof(receive_buffer);
    if (getsockopt(udp, SOL_SOCKET, SO_RCVBUF, &receive_buffer, &option_size) == 0 &&
        receive_buffer < SOCKET_BUFFER)
        fprintf(stderr,
                "the system limits the socket buffer to %d bytes, which loses packets at "
                "high bit rates\n",
                receive_buffer);

    struct pollfd readable = {.fd = udp, .events = POLLIN};
    /* Bound poll even when idle so a stop signal just before poll cannot leave it asleep. */
    int64_t idle_deadline = 0;
    uint64_t previous_frames = 0;
    int have_source = 0;
    uint32_t ssrc = 0;
    while (!stop && r.frames != r.limit)
    {
        int64_t now = monotonic_ms();
        if (now < 0)
        {
            perror("monotonic clock");
            goto done;
        }
        if (r.limit != UINT64_MAX && (idle_deadline == 0 || previous_frames != r.frames))
        {
            idle_deadline = now + (int64_t)idle_timeout_ms;
            previous_frames = r.frames;
        }
        int64_t deadline = gap_deadline(&r);
        if (now >= deadline)
        {
            if (!consume_packets(&r, 1) || !consume_in_order(&r))
                goto done;
            continue;
        }
        if (idle_deadline != 0 && idle_deadline < deadline)
            deadline = idle_deadline;
        if (now >= deadline)
        {
            fprintf(stderr, "idle timeout waiting for a complete frame\n");
            break;
        }
        int64_t wait_ms = deadline - now;
        int ready = poll(&readable, 1, wait_ms > 250 ? 250 : (int)wait_ms);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0 || (ready > 0 && (readable.revents & POLLIN) == 0))
        {
            fprintf(stderr, "RTP socket poll failed\n");
            goto done;
        }
        if (ready == 0)
            continue;

        uint8_t datagram[65536];
        struct sockaddr_in from;
        socklen_t from_size = sizeof(from);
        ssize_t bytes =
            recvfrom(udp, datagram, sizeof(datagram), 0, (struct sockaddr *)&from, &from_size);
        if (bytes < 0 && errno == EINTR)
            continue;
        if (bytes < 0)
        {
            perror("receive RTP packet");
            goto done;
        }
        /* The join does not filter every socket: on macOS loopback, other sources still
         * arrive. */
        if (s.filtered && from.sin_addr.s_addr != s.source.s_addr)
            continue;
        rtp_packet_view packet;
        if (rtp_packet_parse(datagram, (size_t)bytes, &packet) != RTP_STATUS_OK ||
            packet.payload_type != s.payload_type ||
            packet.payload_size <= JXSV_PAYLOAD_HEADER_SIZE || packet.payload_size > MAX_PAYLOAD)
            continue;
        if (!have_source)
        {
            ssrc = packet.ssrc;
            r.next = packet.sequence_number;
            have_source = 1;
        }
        if (packet.ssrc == ssrc)
        {
            int64_t arrived_ms = monotonic_ms();
            if (arrived_ms < 0)
            {
                perror("monotonic clock");
                goto done;
            }
            if (!queue_packet(&r, &packet, arrived_ms))
                goto done;
        }
    }
    if (r.limit == UINT64_MAX || r.frames == r.limit)
        status = EXIT_SUCCESS;
    else
        fprintf(stderr, "incomplete capture: wrote %" PRIu64 " of %" PRIu64 " frames\n", r.frames,
                r.limit);
done:
    if (writer_started)
    {
        /* The writer empties its queue first. */
        pthread_mutex_lock(&r.writer.mutex);
        r.writer.finished = 1;
        pthread_cond_signal(&r.writer.changed);
        pthread_mutex_unlock(&r.writer.mutex);
        pthread_join(writer, NULL);
        if (r.writer.failed)
            status = EXIT_FAILURE;
    }
    pthread_cond_destroy(&r.writer.changed);
    pthread_mutex_destroy(&r.writer.mutex);
    if (r.writer.output != NULL && fclose(r.writer.output) != 0)
    {
        perror(r.writer.path);
        status = EXIT_FAILURE;
    }
    if (udp >= 0)
        close(udp);
    if (r.writer.decoder_open)
        svt_jpeg_xs_decoder_close(&r.writer.decoder);
    for (unsigned i = 0; i < 3; ++i)
        free(r.writer.image.data_yuv[i]);
    fprintf(stderr,
            "frames=%" PRIu64 " missing=%" PRIu64 " duplicates=%" PRIu64 " late=%" PRIu64
            " rejected=%" PRIu64 " dropped=%" PRIu64 "\n",
            r.frames, r.missing, r.duplicates, r.late, r.rejected, r.dropped);
    return status;

usage:
    fprintf(stderr,
            "usage: %s STREAM.sdp (--output FILE | --codestreams FILE) "
            "[--frames N [--idle-timeout-ms N]] [--interface IPV4]\n",
            argv[0]);
    return EXIT_FAILURE;
}
