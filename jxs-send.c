#include <SvtJpegxsEnc.h>
#include <jxsv/jxsv.h>
#include <rtp/rtp.h>

#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum
{
    FPS = 50,
    DEPTH = 10,
    BPP = 3,
    PROFILE = 0x3540, /* Main422.10 */
    SUBLEVEL = 0x04,  /* Sublev3bpp */
    RTP_CLOCK = 90000,
    PAYLOAD_TYPE = 96,
    PAYLOAD_BYTES = 1436,
    DATA_BYTES = PAYLOAD_BYTES - JXSV_PAYLOAD_HEADER_SIZE,
    IPV4_UDP_HEADER_BYTES = 20 + 8,
    PICTURE_BUFFERS = 3,
    MAX_THREADS = 8,
};

static const int64_t frame_period_ns = INT64_C(1000000000) / FPS;
/* Packets due within the same interval leave together. At 2160p50 they are 9 us apart, which is
 * shorter than an operating system can sleep. */
static const int64_t burst_ns = 100000;

typedef struct video_format
{
    const char *name;
    uint16_t width, height;
    uint8_t level;
} video_format;

static const video_format formats[] = {
    {"180p50", 320, 180, 0x04},    /* 1k-1 */
    {"1080p50", 1920, 1080, 0x10}, /* 2k-1 */
    {"2160p50", 3840, 2160, 0x24}, /* 4k-2 */
};

typedef struct sender_options
{
    struct sockaddr_in peer;
    char host[INET_ADDRSTRLEN];
    struct in_addr interface; /* Multicast only: INADDR_ANY lets the routing table choose. */
    uint8_t ttl;
    int multicast;
    const video_format *format;
    const char *input_path;
    const char *dump_path;
    uint32_t frames;
    int sdp_only;
} sender_options;

typedef struct picture_buffer
{
    uint8_t *data;
    size_t size; /* Zero until the producer publishes the picture. */
} picture_buffer;

typedef struct frame_encoder
{
    const sender_options *options;
    FILE *source;
    FILE *dump;
    svt_jpeg_xs_encoder_api_t api;
    svt_jpeg_xs_frame_t input;
    jxsv_picture_segment_metadata metadata;
    int64_t input_start;
    size_t picture_capacity;
    picture_buffer pictures[PICTURE_BUFFERS];
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    int stopped;
} frame_encoder;

static int parse_unsigned(const char *text, unsigned long max, unsigned long *value)
{
    if (*text == '\0' || text[strspn(text, "0123456789")] != '\0')
        return 0;
    errno = 0;
    *value = strtoul(text, NULL, 10);
    return errno == 0 && *value > 0 && *value <= max;
}

static int parse_options(int argc, char **argv, sender_options *options)
{
    const char *destination = "127.0.0.1:5004";
    const char *format = "1080p50";
    for (int i = 1; i < argc; ++i)
    {
        const char *name = argv[i];
        if (strcmp(name, "--sdp-only") == 0)
        {
            options->sdp_only = 1;
            continue;
        }
        if (++i == argc)
            return 0;
        if (strcmp(name, "--to") == 0)
            destination = argv[i];
        else if (strcmp(name, "--format") == 0)
            format = argv[i];
        else if (strcmp(name, "--frames") == 0)
        {
            unsigned long frames;
            if (!parse_unsigned(argv[i], UINT32_MAX, &frames))
                return 0;
            options->frames = (uint32_t)frames;
        }
        else if (strcmp(name, "--codestreams") == 0)
            options->dump_path = argv[i];
        else if (strcmp(name, "--input") == 0)
            options->input_path = argv[i];
        else if (strcmp(name, "--interface") == 0)
        {
            if (inet_pton(AF_INET, argv[i], &options->interface) != 1)
                return 0;
        }
        else if (strcmp(name, "--ttl") == 0)
        {
            unsigned long ttl;
            if (!parse_unsigned(argv[i], UINT8_MAX, &ttl))
                return 0;
            options->ttl = (uint8_t)ttl;
        }
        else
            return 0;
    }
    if (options->sdp_only && options->dump_path != NULL)
        return 0;

    for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i)
        if (strcmp(format, formats[i].name) == 0)
            options->format = &formats[i];
    if (options->format == NULL)
        return 0;

    const char *colon = strchr(destination, ':');
    unsigned long port;
    if (colon == NULL || (size_t)(colon - destination) >= sizeof(options->host) ||
        !parse_unsigned(colon + 1, UINT16_MAX, &port))
        return 0;
    size_t length = (size_t)(colon - destination);
    memcpy(options->host, destination, length);
    options->host[length] = '\0';
    options->peer.sin_family = AF_INET;
    options->peer.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, options->host, &options->peer.sin_addr) != 1)
        return 0;
    uint32_t address = ntohl(options->peer.sin_addr.s_addr);
    options->multicast = (address >> 28u) == 0xeu;
    if (!options->multicast)
        return options->ttl == 0 && options->interface.s_addr == htonl(INADDR_ANY) &&
               address != INADDR_ANY && address != INADDR_BROADCAST;
    /* SMPTE ST 2110-10 §6.5 keeps media out of RFC 5771's Local Network and Internetwork
     * Control Blocks, 224.0.0.0/24 and 224.0.1.0/24. */
    if ((address & 0xfffffe00u) == 0xe0000000u)
        return 0;
    if (options->ttl == 0)
        options->ttl = 1;
    return 1;
}

static int64_t monotonic_ns(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return -1;
    return (int64_t)now.tv_sec * INT64_C(1000000000) + now.tv_nsec;
}

static int64_t wait_until(int64_t deadline)
{
    for (;;)
    {
        int64_t now = monotonic_ns();
        if (now < 0)
            return -1;
        if (now >= deadline)
            return now;
        int64_t remaining = deadline - now;
        struct timespec delay = {(time_t)(remaining / 1000000000), (long)(remaining % 1000000000)};
        if (nanosleep(&delay, NULL) < 0 && errno != EINTR)
            return -1;
    }
}

static void fill_bars(svt_jpeg_xs_image_buffer_t *image, const video_format *format, uint32_t frame)
{
    static const uint16_t bars[][3] = {{832, 512, 512}, {752, 176, 544}, {672, 576, 192},
                                       {592, 240, 224}, {304, 784, 800}, {224, 448, 832},
                                       {144, 848, 480}, {64, 512, 512}};
    size_t width = format->width;
    size_t shift = (size_t)(frame % 160u) * (width / 160u);
    for (size_t component = 0; component < 3; ++component)
    {
        uint16_t *plane = image->data_yuv[component];
        size_t stride = image->stride[component];
        for (size_t x = 0; x < stride; ++x)
        {
            size_t bar = ((x * (width / stride) + shift) % width) * 8u / width;
            plane[x] = bars[bar][component];
        }
        for (size_t y = 1; y < format->height; ++y)
            memcpy(plane + y * stride, plane, stride * sizeof(*plane));
    }
}

static int print_sdp(const jxsv_media_parameters *media, const sender_options *options,
                     const char *origin, uint64_t session, uint64_t bitrate_kbps)
{
    char fmtp[512];
    size_t length;
    if (jxsv_media_parameters_serialize(media, fmtp, sizeof(fmtp), &length) != JXSV_STATUS_OK)
        return -1;
    /* RFC 8866 §5.7 requires a TTL on an IPv4 multicast address. */
    char ttl[8] = "";
    if (options->multicast)
        snprintf(ttl, sizeof(ttl), "/%u", (unsigned)options->ttl);
    if (printf("v=0\r\no=- %" PRIu64 " 0 IN IP4 %s\r\ns=JPEG XS %s\r\nc=IN IP4 %s%s\r\n"
               "t=0 0\r\nm=video %u RTP/AVP %u\r\nb=AS:%" PRIu64 "\r\n",
               session, origin, options->format->name, options->host, ttl,
               (unsigned)ntohs(options->peer.sin_port), (unsigned)PAYLOAD_TYPE, bitrate_kbps) < 0)
        return -1;
    /* Receivers can join this sender alone (SMPTE ST 2110-10 §8.4, RFC 4570). */
    if (options->multicast &&
        printf("a=source-filter: incl IN IP4 %s %s\r\n", options->host, origin) < 0)
        return -1;
    if (printf("a=rtpmap:%u jxsv/%u\r\na=fmtp:%u %.*s\r\n"
               /* The RTP clock follows this host's free-running clock, with a random offset,
                * not PTP. */
               "a=ts-refclk:local\r\na=mediaclk:sender\r\n",
               (unsigned)PAYLOAD_TYPE, (unsigned)RTP_CLOCK, (unsigned)PAYLOAD_TYPE, (int)length,
               fmtp) < 0)
        return -1;
    return fflush(stdout);
}

static FILE *open_raw_input(const char *path, const video_format *format, uint32_t *frames)
{
    FILE *source = fopen(path, "rb");
    struct stat input;
    if (source == NULL || fstat(fileno(source), &input) < 0)
    {
        perror(path);
        if (source != NULL)
            fclose(source);
        return NULL;
    }
    /* Each pixel accounts for one Y sample and half of each chroma sample. */
    uint64_t bytes_per_frame = (uint64_t)format->width * format->height * 4u;
    uint64_t available = (uint64_t)input.st_size / bytes_per_frame;
    if (available == 0 || (uint64_t)input.st_size % bytes_per_frame != 0 || available > UINT32_MAX)
        fprintf(stderr, "raw input must be a file with complete %ux%u yuv422p10le frames\n",
                (unsigned)format->width, (unsigned)format->height);
    else if (*frames > available)
        fprintf(stderr, "raw input has %" PRIu64 " frames, fewer than --frames\n", available);
    else
    {
        if (*frames == 0)
            *frames = (uint32_t)available;
        return source;
    }
    fclose(source);
    return NULL;
}

static void stop_encoding(frame_encoder *encoder)
{
    pthread_mutex_lock(&encoder->mutex);
    encoder->stopped = 1;
    pthread_cond_signal(&encoder->changed);
    pthread_mutex_unlock(&encoder->mutex);
}

static void *encode_frames(void *arg)
{
    frame_encoder *encoder = arg;
    const sender_options *options = encoder->options;
    svt_jpeg_xs_frame_t *input = &encoder->input;
    int64_t input_deadline = encoder->input_start;

    for (uint32_t i = 0; i < options->frames; ++i)
    {
        picture_buffer *picture = &encoder->pictures[i % PICTURE_BUFFERS];
        pthread_mutex_lock(&encoder->mutex);
        while (picture->size != 0 && !encoder->stopped)
            pthread_cond_wait(&encoder->changed, &encoder->mutex);
        int stopped = encoder->stopped;
        pthread_mutex_unlock(&encoder->mutex);
        if (stopped)
            return NULL;

        /* Read file frames at the cadence of a live source. */
        int64_t ready = wait_until(input_deadline);
        if (ready < 0)
        {
            perror("wait for input frame deadline");
            goto failed;
        }
        if (ready - input_deadline >= frame_period_ns)
            input_deadline = ready;
        input_deadline += frame_period_ns;

        if (encoder->source == NULL)
            fill_bars(&input->image, options->format, i);
        else
        {
            /* SVT-JPEG-XS reads native 16-bit words, which match yuv422p10le on the
             * little-endian hosts this example targets. */
            for (unsigned plane = 0; plane < 3; ++plane)
                if (fread(input->image.data_yuv[plane], 1, input->image.alloc_size[plane],
                          encoder->source) != input->image.alloc_size[plane])
                {
                    fprintf(stderr, "cannot read raw frame %" PRIu32 " from %s\n", i,
                            options->input_path);
                    goto failed;
                }
        }

        svt_jpeg_xs_frame_t encoded;
        SvtJxsErrorType_t err = svt_jpeg_xs_encoder_send_picture(&encoder->api, input, 1);
        if (err == SvtJxsErrorNone)
            err = svt_jpeg_xs_encoder_get_packet(&encoder->api, &encoded, 1);
        if (err != SvtJxsErrorNone || !encoded.bitstream.last_packet_in_frame ||
            !encoded.bitstream.ready_to_release || !encoded.image.ready_to_release)
        {
            fprintf(stderr, "SVT-JPEG-XS could not encode frame %" PRIu32 " (0x%x)\n", i,
                    (unsigned)err);
            goto failed;
        }
        const uint8_t *codestream = encoded.bitstream.buffer;
        size_t bytes = encoded.bitstream.used_size;
        /* The SDP's bit rate and the pacing assume that every frame has the same size. */
        if (bytes != input->bitstream.allocation_size)
        {
            fprintf(stderr, "frame %" PRIu32 " has %zu bytes, not %" PRIu32 "\n", i, bytes,
                    input->bitstream.allocation_size);
            goto failed;
        }
        if (encoder->dump != NULL && fwrite(codestream, 1, bytes, encoder->dump) != bytes)
        {
            perror(options->dump_path);
            goto failed;
        }

        size_t picture_size;
        jxsv_status status =
            jxsv_picture_segment_build(&encoder->metadata, codestream, bytes, picture->data,
                                       encoder->picture_capacity, &picture_size);
        if (status != JXSV_STATUS_OK)
        {
            fprintf(stderr, "cannot build JPEG XS picture %" PRIu32 " (%d)\n", i, (int)status);
            goto failed;
        }

        /* The packetizer borrows the picture until the sender marks this slot empty. */
        pthread_mutex_lock(&encoder->mutex);
        picture->size = picture_size;
        pthread_cond_signal(&encoder->changed);
        pthread_mutex_unlock(&encoder->mutex);
    }
    return NULL;

failed:
    stop_encoding(encoder);
    return NULL;
}

static int send_frame_packets(int udp, jxsv_packetizer *packetizer, rtp_packet *rtp,
                              int64_t *frame_start)
{
    uint8_t datagram[1500];
    rtp_packet packet = *rtp;
    size_t header_size;
    if (rtp_packet_header_size(&packet, &header_size) != RTP_STATUS_OK ||
        header_size > sizeof(datagram) - PAYLOAD_BYTES)
    {
        fprintf(stderr, "RTP header does not fit the packet buffer\n");
        return 0;
    }
    size_t frame_packets;
    if (jxsv_packetizer_frame_packets(packetizer, &frame_packets) != JXSV_STATUS_OK)
    {
        fprintf(stderr, "JPEG XS packetizer has no frame to send\n");
        return 0;
    }
    int64_t count = (int64_t)frame_packets;
    int64_t index = 0;
    uint8_t *body = datagram + header_size;
    jxsv_packetizer_packet payload;
    jxsv_status status;
    while ((status = jxsv_packetizer_next(packetizer, &payload)) == JXSV_STATUS_OK)
    {
        memcpy(body, payload.payload_header, JXSV_PAYLOAD_HEADER_SIZE);
        memcpy(body + JXSV_PAYLOAD_HEADER_SIZE, payload.data, payload.data_size);
        packet.marker = payload.marker;
        packet.payload = body;
        packet.payload_size = JXSV_PAYLOAD_HEADER_SIZE + payload.data_size;
        size_t written;
        if (rtp_packet_write(&packet, datagram, sizeof(datagram), &written) != RTP_STATUS_OK)
        {
            fprintf(stderr, "cannot write RTP packet\n");
            return 0;
        }
        int64_t offset = frame_period_ns * index++ / count;
        int64_t scheduled = *frame_start + offset - offset % burst_ns;
        int64_t ready = wait_until(scheduled);
        if (ready < 0)
        {
            perror("wait for RTP packet deadline");
            return 0;
        }
        /* A sleep always ends a little late, and the packets due by then follow at once, which
         * holds the frame rate. After a real stall, move the schedule instead of sending the
         * backlog as a burst. */
        if (ready - scheduled >= frame_period_ns / 2)
            *frame_start += ready - scheduled;
        /* A connected socket reports an earlier ICMP port unreachable here. Keep streaming so
         * that the receiver can start or restart at any time. */
        ssize_t sent = send(udp, datagram, written, 0);
        if (sent != (ssize_t)written && !(sent < 0 && errno == ECONNREFUSED))
        {
            perror("send RTP packet");
            return 0;
        }
        ++packet.sequence_number;
    }
    if (status != JXSV_STATUS_DONE)
    {
        fprintf(stderr, "JPEG XS packetizer stopped early (%d)\n", (int)status);
        return 0;
    }
    rtp->sequence_number = packet.sequence_number;
    *frame_start += frame_period_ns;
    return 1;
}

int main(int argc, char **argv)
{
    sender_options options = {0};
    if (!parse_options(argc, argv, &options))
    {
        fprintf(stderr,
                "usage: %s [--to IPV4:PORT [--interface IPV4] [--ttl N]] "
                "[--format 180p50|1080p50|2160p50] [--input FILE.yuv] "
                "[--sdp-only | [--frames N] [--codestreams FILE]]\n",
                argv[0]);
        return EXIT_FAILURE;
    }

    int result = EXIT_FAILURE;
    int udp = -1;
    frame_encoder encoder = {.options = &options,
                             .mutex = PTHREAD_MUTEX_INITIALIZER,
                             .changed = PTHREAD_COND_INITIALIZER};
    int encoder_open = 0;
    pthread_t worker;
    int worker_started = 0;
    const video_format *format = options.format;
    if (!options.sdp_only && options.input_path != NULL)
    {
        encoder.source = open_raw_input(options.input_path, format, &options.frames);
        if (encoder.source == NULL)
            goto done;
    }
    else if (options.frames == 0)
        options.frames = FPS;

    udp = socket(AF_INET, SOCK_DGRAM, 0);
    if (udp < 0)
    {
        perror("UDP socket");
        goto done;
    }
    unsigned char ttl = options.ttl;
    if (options.multicast && (setsockopt(udp, IPPROTO_IP, IP_MULTICAST_IF, &options.interface,
                                         sizeof(options.interface)) < 0 ||
                              setsockopt(udp, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl)) < 0))
    {
        perror("multicast interface or TTL");
        goto done;
    }
    /* The local address becomes the SDP origin and the multicast source. */
    struct sockaddr_in local;
    socklen_t local_size = sizeof(local);
    char origin[INET_ADDRSTRLEN];
    if (connect(udp, (const struct sockaddr *)&options.peer, sizeof(options.peer)) < 0 ||
        getsockname(udp, (struct sockaddr *)&local, &local_size) < 0 ||
        inet_ntop(AF_INET, &local.sin_addr, origin, sizeof(origin)) == NULL)
    {
        perror("UDP destination");
        goto done;
    }
    struct
    {
        uint32_t sequence, timestamp, ssrc, session_hi, session_lo;
    } random_ids;
    FILE *random = fopen("/dev/urandom", "rb");
    size_t read = random == NULL ? 0 : fread(&random_ids, sizeof(random_ids), 1, random);
    if (random != NULL)
        fclose(random);
    if (read != 1)
    {
        fprintf(stderr, "cannot generate RTP identifiers\n");
        goto done;
    }

    /* One description of the stream feeds the SDP, the boxes before every codestream, and the
     * packetizer. libjxsv checks that the three agree before the SDP announces them. */
    const jxsv_media_parameters media = {
        .present = JXSV_MEDIA_PACKETMODE | JXSV_MEDIA_TRANSMODE | JXSV_MEDIA_PROFILE |
                   JXSV_MEDIA_LEVEL | JXSV_MEDIA_SUBLEVEL | JXSV_MEDIA_DEPTH | JXSV_MEDIA_WIDTH |
                   JXSV_MEDIA_HEIGHT | JXSV_MEDIA_EXACTFRAMERATE | JXSV_MEDIA_SAMPLING |
                   JXSV_MEDIA_COLORIMETRY | JXSV_MEDIA_TCS | JXSV_MEDIA_RANGE,
        .frame_rate_numerator = FPS,
        .frame_rate_denominator = 1,
        .profile = PROFILE,
        .level = format->level,
        .sublevel = SUBLEVEL,
        .width = format->width,
        .height = format->height,
        .packetmode = JXSV_PACKETIZATION_CODESTREAM,
        .transmode = JXSV_TRANSMISSION_SEQUENTIAL,
        .depth = DEPTH,
        .sampling = JXSV_MEDIA_SAMPLING_YCBCR_422,
        .colorimetry = JXSV_MEDIA_COLOR_BT709,
        .tcs = JXSV_MEDIA_TCS_SDR,
        .range = JXSV_MEDIA_RANGE_NARROW,
    };
    /* Zero leaves the time code at 00:00:00:00, no time code, and the sampling structure at
     * 4:2:2. */
    encoder.metadata = (jxsv_picture_segment_metadata){
        .maximum_bitrate_mbps =
            ((uint32_t)media.width * media.height * BPP * FPS + 999999u) / 1000000u,
        .frame_rate_numerator = media.frame_rate_numerator,
        .frame_rate_denominator = media.frame_rate_denominator,
        .sample_bit_depth = media.depth,
        .ppih = media.profile,
        .plev = (uint16_t)((media.level << 8) | media.sublevel),
        .colour_primaries = 1,
        .transfer_characteristics = 1,
        .matrix_coefficients = 1,
    };
    jxsv_stream_config stream = {
        .transmission_mode = JXSV_TRANSMISSION_SEQUENTIAL,
        .packetization_mode = JXSV_PACKETIZATION_CODESTREAM,
        .scan_mode = JXSV_SCAN_PROGRESSIVE,
        .maximum_payload_size = PAYLOAD_BYTES,
        .width = media.width,
        .height = media.height,
    };
    uint32_t mismatches = 0;
    if (jxsv_media_parameters_validate(&media, &stream, &encoder.metadata, &mismatches) !=
        JXSV_STATUS_OK)
    {
        fprintf(stderr, "SDP disagrees with the stream (JXSV_MEDIA_* 0x%" PRIx32 ")\n", mismatches);
        goto done;
    }
    if (svt_jpeg_xs_encoder_load_default_parameters(
            SVT_JPEGXS_API_VER_MAJOR, SVT_JPEGXS_API_VER_MINOR, &encoder.api) != SvtJxsErrorNone)
    {
        fprintf(stderr, "cannot load encoder defaults\n");
        goto done;
    }
    encoder.api.source_width = media.width;
    encoder.api.source_height = media.height;
    encoder.api.input_bit_depth = media.depth;
    encoder.api.colour_format = COLOUR_FORMAT_PLANAR_YUV422;
    encoder.api.bpp_numerator = BPP;
    encoder.api.profile_ppih_override = encoder.metadata.ppih;
    encoder.api.level_plev_override = encoder.metadata.plev;
    encoder.api.verbose = VERBOSE_NONE;
    /* The default of one coding thread is too slow for 2160p50. */
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    encoder.api.threads_num = cores < 1 ? 1u : cores < MAX_THREADS ? (uint32_t)cores : MAX_THREADS;
    /* At a constant bit rate the encoder's codestream size is exact, so every frame is known
     * to fill the same number of packets before the first one is encoded. */
    svt_jpeg_xs_image_config_t image_config;
    if (svt_jpeg_xs_encoder_get_image_config(
            SVT_JPEGXS_API_VER_MAJOR, SVT_JPEGXS_API_VER_MINOR, &encoder.api, &image_config,
            &encoder.input.bitstream.allocation_size) != SvtJxsErrorNone ||
        jxsv_picture_segment_size(&encoder.metadata, encoder.input.bitstream.allocation_size,
                                  &encoder.picture_capacity) != JXSV_STATUS_OK)
    {
        fprintf(stderr, "cannot size JPEG XS frames\n");
        goto done;
    }
    size_t packets_per_frame = (encoder.picture_capacity + DATA_BYTES - 1u) / DATA_BYTES;
    rtp_packet rtp = {.payload_type = PAYLOAD_TYPE,
                      .sequence_number = (uint16_t)random_ids.sequence,
                      .timestamp = random_ids.timestamp,
                      .ssrc = random_ids.ssrc};
    size_t rtp_header_size;
    if (rtp_packet_header_size(&rtp, &rtp_header_size) != RTP_STATUS_OK)
    {
        fprintf(stderr, "cannot size RTP header\n");
        goto done;
    }
    /* SMPTE ST 2110-22 counts whole IP packets and rounds up to whole kilobits per second. */
    uint64_t frame_bits =
        8u *
        (encoder.picture_capacity +
         packets_per_frame * (IPV4_UDP_HEADER_BYTES + rtp_header_size + JXSV_PAYLOAD_HEADER_SIZE));
    uint64_t bitrate_kbps = (frame_bits * FPS + 999u) / 1000u;

    uint64_t session_id = ((uint64_t)random_ids.session_hi << 32) | random_ids.session_lo;
    if (print_sdp(&media, &options, origin, session_id, bitrate_kbps) < 0)
    {
        fprintf(stderr, "cannot write SDP\n");
        goto done;
    }
    if (options.sdp_only)
    {
        result = EXIT_SUCCESS;
        goto done;
    }

    if (svt_jpeg_xs_encoder_init(SVT_JPEGXS_API_VER_MAJOR, SVT_JPEGXS_API_VER_MINOR,
                                 &encoder.api) != SvtJxsErrorNone)
    {
        fprintf(stderr, "cannot initialize SVT-JPEG-XS encoder\n");
        goto done;
    }
    encoder_open = 1;
    for (unsigned i = 0; i < 3; ++i)
    {
        encoder.input.image.stride[i] = image_config.components[i].width;
        encoder.input.image.alloc_size[i] = image_config.components[i].byte_size;
        encoder.input.image.data_yuv[i] = malloc(encoder.input.image.alloc_size[i]);
        if (encoder.input.image.data_yuv[i] == NULL)
        {
            fprintf(stderr, "cannot allocate raw image planes\n");
            goto done;
        }
    }

    encoder.input.bitstream.buffer = malloc(encoder.input.bitstream.allocation_size);
    if (encoder.input.bitstream.buffer == NULL)
    {
        perror("allocate JPEG XS codestream");
        goto done;
    }
    for (size_t i = 0; i < PICTURE_BUFFERS; ++i)
    {
        encoder.pictures[i].data = malloc(encoder.picture_capacity);
        if (encoder.pictures[i].data == NULL)
        {
            perror("allocate JPEG XS picture");
            goto done;
        }
    }
    stream.maximum_picture_size = encoder.picture_capacity;
    stream.maximum_packets = packets_per_frame;
    jxsv_packetizer packetizer;
    if (jxsv_packetizer_init(&packetizer, &stream, NULL, 0) != JXSV_STATUS_OK)
    {
        fprintf(stderr, "cannot initialize JPEG XS packetizer\n");
        goto done;
    }

    if (options.dump_path != NULL && (encoder.dump = fopen(options.dump_path, "wb")) == NULL)
    {
        perror(options.dump_path);
        goto done;
    }

    encoder.input_start = monotonic_ns();
    if (encoder.input_start < 0)
    {
        perror("monotonic clock");
        goto done;
    }
    /* An encoder that keeps up with the input finishes a frame within one frame period. */
    int64_t frame_start = encoder.input_start + frame_period_ns;
    int err = pthread_create(&worker, NULL, encode_frames, &encoder);
    if (err != 0)
    {
        fprintf(stderr, "cannot start encoder thread: %s\n", strerror(err));
        goto done;
    }
    worker_started = 1;
    for (uint32_t i = 0; i < options.frames; ++i)
    {
        picture_buffer *picture = &encoder.pictures[i % PICTURE_BUFFERS];
        pthread_mutex_lock(&encoder.mutex);
        while (picture->size == 0 && !encoder.stopped)
            pthread_cond_wait(&encoder.changed, &encoder.mutex);
        size_t picture_size = picture->size;
        pthread_mutex_unlock(&encoder.mutex);
        if (picture_size == 0)
            goto done;

        jxsv_frame frame = {{picture->data, NULL}, {picture_size, 0}};
        jxsv_status status = jxsv_packetizer_begin_frame(&packetizer, &frame);
        if (status != JXSV_STATUS_OK)
        {
            fprintf(stderr, "cannot packetize frame %" PRIu32 " (%d)\n", i, (int)status);
            goto done;
        }

        if (!send_frame_packets(udp, &packetizer, &rtp, &frame_start))
            goto done;
        rtp.timestamp += RTP_CLOCK / FPS;

        pthread_mutex_lock(&encoder.mutex);
        picture->size = 0;
        pthread_cond_signal(&encoder.changed);
        pthread_mutex_unlock(&encoder.mutex);
    }
    result = EXIT_SUCCESS;

done:
    if (worker_started)
    {
        stop_encoding(&encoder);
        pthread_join(worker, NULL);
    }
    pthread_cond_destroy(&encoder.changed);
    pthread_mutex_destroy(&encoder.mutex);
    if (encoder.source != NULL)
        fclose(encoder.source);
    if (encoder.dump != NULL && fclose(encoder.dump) != 0)
    {
        perror(options.dump_path);
        result = EXIT_FAILURE;
    }
    if (udp >= 0)
        close(udp);
    if (encoder_open)
        svt_jpeg_xs_encoder_close(&encoder.api);
    for (size_t i = 0; i < PICTURE_BUFFERS; ++i)
        free(encoder.pictures[i].data);
    for (unsigned i = 0; i < 3; ++i)
        free(encoder.input.image.data_yuv[i]);
    free(encoder.input.bitstream.buffer);
    return result;
}
