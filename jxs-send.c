/* Encodes video as JPEG XS and streams it as RTP. main, at the end, runs these steps:
 *
 * 1. describe_stream describes the video in the three forms libjxsv uses, which checks that they
 *    agree.
 * 2. print_sdp announces the stream, with an a=fmtp line from libjxsv.
 * 3. send_stream repeats, for every frame:
 *    - start_encoding and finish_encoding turn a picture into a codestream (SVT-JPEG-XS).
 *    - send_picture splits it into payloads (libjxsv), puts an RTP header in front of each
 *      (librtp), and sends them on time. */

#include <SvtJpegxsEnc.h>
#include <jxsv/jxsv.h>
#include <rtp/rtp.h>

#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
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
    PAYLOAD_BYTES = 1436, /* With the RTP, UDP, and IP headers, this stays below 1500 bytes. */
    ENCODER_FRAMES = 2,   /* One is being encoded while the other is being sent. */
    MAX_THREADS = 8,
    /* Packets leave in small bursts. At 2160p50 single ones would be 9 us apart, which is shorter
     * than an operating system can sleep. */
    BURST_PACKETS = 4,
};

static const int64_t frame_period_ns = INT64_C(1000000000) / FPS;

/* When the current frame starts, and the earliest time for the next burst, both in nanoseconds. */
typedef struct packet_schedule
{
    int64_t frame_start, next_burst;
} packet_schedule;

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
    int multicast;
    struct in_addr interface; /* Multicast only: INADDR_ANY lets the routing table choose. */
    uint8_t ttl;
    const video_format *format;
    const char *input_path;
    const char *dump_path;
    uint32_t frames;
    int sdp_only;
} sender_options;

static int parse_unsigned(const char *text, unsigned long max, unsigned long *value)
{
    if (*text == '\0' || text[strspn(text, "0123456789")] != '\0')
        return 0;
    errno = 0;
    *value = strtoul(text, NULL, 10);
    return errno == 0 && *value > 0 && *value <= max;
}

static int parse_destination(const char *text, struct sockaddr_in *peer)
{
    char host[INET_ADDRSTRLEN];
    const char *colon = strchr(text, ':');
    unsigned long port;
    if (colon == NULL || (size_t)(colon - text) >= sizeof(host) ||
        !parse_unsigned(colon + 1, UINT16_MAX, &port))
        return 0;
    snprintf(host, sizeof(host), "%.*s", (int)(colon - text), text);
    peer->sin_family = AF_INET;
    peer->sin_port = htons((uint16_t)port);
    return inet_pton(AF_INET, host, &peer->sin_addr) == 1;
}

static int parse_options(int argc, char **argv, sender_options *options)
{
    const char *destination = "127.0.0.1:5004";
    const char *format = "1080p50";
    unsigned long frames = 0, ttl = 0;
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
        const char *value = argv[i];
        int valid = 1;
        if (strcmp(name, "--to") == 0)
            destination = value;
        else if (strcmp(name, "--format") == 0)
            format = value;
        else if (strcmp(name, "--input") == 0)
            options->input_path = value;
        else if (strcmp(name, "--codestreams") == 0)
            options->dump_path = value;
        else if (strcmp(name, "--frames") == 0)
            valid = parse_unsigned(value, UINT32_MAX, &frames);
        else if (strcmp(name, "--ttl") == 0)
            valid = parse_unsigned(value, UINT8_MAX, &ttl);
        else if (strcmp(name, "--interface") == 0)
            valid = inet_pton(AF_INET, value, &options->interface) == 1;
        else
            valid = 0;
        if (!valid)
            return 0;
    }
    options->frames = (uint32_t)frames;
    for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i)
        if (strcmp(format, formats[i].name) == 0)
            options->format = &formats[i];
    if (options->format == NULL || !parse_destination(destination, &options->peer))
        return 0;

    uint32_t address = ntohl(options->peer.sin_addr.s_addr);
    options->multicast = (address >> 28u) == 0xeu;
    if (!options->multicast)
        return ttl == 0 && options->interface.s_addr == htonl(INADDR_ANY) &&
               address != INADDR_ANY && address != INADDR_BROADCAST;
    options->ttl = ttl == 0 ? 1 : (uint8_t)ttl;
    /* 224.0.0.0/24 and 224.0.1.0/24 carry network control traffic (RFC 5771 sections 4 and 5). */
    return (address & 0xfffffe00u) != 0xe0000000u;
}

/* The same stream in the three forms that libjxsv uses. */
typedef struct stream_description
{
    jxsv_media_parameters sdp;           /* The a=fmtp line. */
    jxsv_picture_segment_metadata boxes; /* What precedes every codestream. */
    jxsv_stream_config config;           /* How the packetizer splits it. */
} stream_description;

static int describe_stream(const video_format *format, stream_description *stream)
{
    stream->sdp = (jxsv_media_parameters){
        .present = JXSV_MEDIA_PACKETMODE | JXSV_MEDIA_TRANSMODE | JXSV_MEDIA_PROFILE |
                   JXSV_MEDIA_LEVEL | JXSV_MEDIA_SUBLEVEL | JXSV_MEDIA_DEPTH | JXSV_MEDIA_WIDTH |
                   JXSV_MEDIA_HEIGHT | JXSV_MEDIA_EXACTFRAMERATE | JXSV_MEDIA_SAMPLING |
                   JXSV_MEDIA_COLORIMETRY | JXSV_MEDIA_TCS | JXSV_MEDIA_RANGE,
        .packetmode = JXSV_PACKETIZATION_CODESTREAM,
        .transmode = JXSV_TRANSMISSION_SEQUENTIAL,
        .profile = PROFILE,
        .level = format->level,
        .sublevel = SUBLEVEL,
        .depth = DEPTH,
        .width = format->width,
        .height = format->height,
        .frame_rate_numerator = FPS,
        .frame_rate_denominator = 1,
        .sampling = JXSV_MEDIA_SAMPLING_YCBCR_422,
        .colorimetry = JXSV_MEDIA_COLOR_BT709,
        .tcs = JXSV_MEDIA_TCS_SDR,
        .range = JXSV_MEDIA_RANGE_NARROW,
    };
    stream->boxes = (jxsv_picture_segment_metadata){
        .maximum_bitrate_mbps =
            ((uint32_t)format->width * format->height * BPP * FPS + 999999u) / 1000000u,
        .frame_rate_numerator = FPS,
        .frame_rate_denominator = 1,
        .sample_bit_depth = DEPTH,
        .sampling_structure = 0, /* 4:2:2 */
        .ppih = PROFILE,
        .plev = (uint16_t)((format->level << 8) | SUBLEVEL),
        .colour_primaries = 1, /* BT.709, here and in the next two fields */
        .transfer_characteristics = 1,
        .matrix_coefficients = 1,
    };
    stream->config = (jxsv_stream_config){
        .transmission_mode = JXSV_TRANSMISSION_SEQUENTIAL,
        .packetization_mode = JXSV_PACKETIZATION_CODESTREAM,
        .scan_mode = JXSV_SCAN_PROGRESSIVE,
        .maximum_payload_size = PAYLOAD_BYTES,
        .width = format->width,
        .height = format->height,
    };
    uint32_t mismatches = 0;
    if (jxsv_media_parameters_validate(&stream->sdp, &stream->config, &stream->boxes,
                                       &mismatches) != JXSV_STATUS_OK)
    {
        fprintf(stderr, "the SDP disagrees with the stream (JXSV_MEDIA_* 0x%" PRIx32 ")\n",
                mismatches);
        return 0;
    }
    return 1;
}

/* Returns a connected UDP socket, or -1. source is the address its packets come from. */
static int open_socket(const sender_options *options, struct in_addr *source)
{
    int udp = socket(AF_INET, SOCK_DGRAM, 0);
    unsigned char ttl = options->ttl;
    struct sockaddr_in local;
    socklen_t local_size = sizeof(local);
    if (udp < 0 ||
        (options->multicast &&
         (setsockopt(udp, IPPROTO_IP, IP_MULTICAST_IF, &options->interface,
                     sizeof(options->interface)) < 0 ||
          setsockopt(udp, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl)) < 0)) ||
        connect(udp, (const struct sockaddr *)&options->peer, sizeof(options->peer)) < 0 ||
        getsockname(udp, (struct sockaddr *)&local, &local_size) < 0)
    {
        perror("open UDP socket");
        if (udp >= 0)
            close(udp);
        return -1;
    }
    *source = local.sin_addr;
    return udp;
}

static int print_sdp(const jxsv_media_parameters *parameters, const sender_options *options,
                     struct in_addr source, uint64_t session)
{
    char fmtp[512], from[INET_ADDRSTRLEN], to[INET_ADDRSTRLEN];
    size_t fmtp_size;
    if (jxsv_media_parameters_serialize(parameters, fmtp, sizeof(fmtp), &fmtp_size) !=
            JXSV_STATUS_OK ||
        inet_ntop(AF_INET, &source, from, sizeof(from)) == NULL ||
        inet_ntop(AF_INET, &options->peer.sin_addr, to, sizeof(to)) == NULL)
        return 0;
    /* A multicast address needs its TTL (RFC 8866 section 5.7). */
    char ttl[8] = "";
    if (options->multicast)
        snprintf(ttl, sizeof(ttl), "/%u", (unsigned)options->ttl);
    printf("v=0\r\n"
           "o=- %" PRIu64 " 0 IN IP4 %s\r\n"
           "s=JPEG XS %s\r\n"
           "c=IN IP4 %s%s\r\n"
           "t=0 0\r\n"
           "m=video %u RTP/AVP %d\r\n",
           session, from, options->format->name, to, ttl, (unsigned)ntohs(options->peer.sin_port),
           PAYLOAD_TYPE);
    /* Receivers can join this sender alone (RFC 4570). */
    if (options->multicast)
        printf("a=source-filter: incl IN IP4 %s %s\r\n", to, from);
    printf("a=rtpmap:%d jxsv/%d\r\n"
           "a=fmtp:%d %.*s\r\n",
           PAYLOAD_TYPE, RTP_CLOCK, PAYLOAD_TYPE, (int)fmtp_size, fmtp);
    return fflush(stdout) == 0 && !ferror(stdout);
}

typedef struct frame_encoder
{
    svt_jpeg_xs_encoder_api_t api;
    int open;
    svt_jpeg_xs_frame_t frames[ENCODER_FRAMES];
    uint8_t *picture; /* The boxes and codestream of the frame being sent. */
    size_t picture_capacity;
    FILE *input; /* NULL for color bars. */
    FILE *dump;
} frame_encoder;

/* Opens the raw input, and sets frames to the whole file if it is 0. */
static FILE *open_input(const char *path, const video_format *format, uint32_t *frames)
{
    FILE *input = fopen(path, "rb");
    struct stat file;
    if (input == NULL || fstat(fileno(input), &file) < 0)
    {
        perror(path);
        if (input != NULL)
            fclose(input);
        return NULL;
    }
    /* Each pixel has one Y sample and half of each chroma sample, in two bytes each. */
    uint64_t frame_bytes = (uint64_t)format->width * format->height * 4u;
    uint64_t available = (uint64_t)file.st_size / frame_bytes;
    if (available == 0 || (uint64_t)file.st_size % frame_bytes != 0 || available > UINT32_MAX)
        fprintf(stderr, "raw input must be a file with complete %ux%u yuv422p10le frames\n",
                (unsigned)format->width, (unsigned)format->height);
    else if (*frames > available)
        fprintf(stderr, "raw input has %" PRIu64 " frames, fewer than --frames\n", available);
    else
    {
        if (*frames == 0)
            *frames = (uint32_t)available;
        return input;
    }
    fclose(input);
    return NULL;
}

static int open_encoder(frame_encoder *encoder, const stream_description *stream)
{
    svt_jpeg_xs_encoder_api_t *api = &encoder->api;
    svt_jpeg_xs_image_config_t image;
    uint32_t codestream_size;
    if (svt_jpeg_xs_encoder_load_default_parameters(
            SVT_JPEGXS_API_VER_MAJOR, SVT_JPEGXS_API_VER_MINOR, api) != SvtJxsErrorNone)
        return 0;
    api->source_width = stream->config.width;
    api->source_height = stream->config.height;
    api->input_bit_depth = DEPTH;
    api->colour_format = COLOUR_FORMAT_PLANAR_YUV422;
    api->bpp_numerator = BPP;
    api->profile_ppih_override = stream->boxes.ppih;
    api->level_plev_override = stream->boxes.plev;
    api->verbose = VERBOSE_NONE;
    /* The default of one coding thread is too slow for 2160p50. */
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    api->threads_num = cores < 1 ? 1u : cores < MAX_THREADS ? (uint32_t)cores : MAX_THREADS;
    if (svt_jpeg_xs_encoder_get_image_config(SVT_JPEGXS_API_VER_MAJOR, SVT_JPEGXS_API_VER_MINOR,
                                             api, &image, &codestream_size) != SvtJxsErrorNone ||
        svt_jpeg_xs_encoder_init(SVT_JPEGXS_API_VER_MAJOR, SVT_JPEGXS_API_VER_MINOR, api) !=
            SvtJxsErrorNone)
        return 0;
    encoder->open = 1;

    if (jxsv_picture_segment_size(&stream->boxes, codestream_size, &encoder->picture_capacity) !=
            JXSV_STATUS_OK ||
        (encoder->picture = malloc(encoder->picture_capacity)) == NULL)
        return 0;
    for (size_t i = 0; i < ENCODER_FRAMES; ++i)
    {
        svt_jpeg_xs_frame_t *frame = &encoder->frames[i];
        frame->bitstream.allocation_size = codestream_size;
        if ((frame->bitstream.buffer = malloc(codestream_size)) == NULL)
            return 0;
        for (size_t plane = 0; plane < 3; ++plane)
        {
            frame->image.stride[plane] = image.components[plane].width;
            frame->image.alloc_size[plane] = image.components[plane].byte_size;
            if ((frame->image.data_yuv[plane] = malloc(image.components[plane].byte_size)) == NULL)
                return 0;
        }
    }
    return 1;
}

/* Returns 0 if the saved codestreams are incomplete. */
static int close_encoder(frame_encoder *encoder)
{
    if (encoder->open)
        svt_jpeg_xs_encoder_close(&encoder->api);
    for (size_t i = 0; i < ENCODER_FRAMES; ++i)
    {
        free(encoder->frames[i].bitstream.buffer);
        for (size_t plane = 0; plane < 3; ++plane)
            free(encoder->frames[i].image.data_yuv[plane]);
    }
    free(encoder->picture);
    if (encoder->input != NULL)
        fclose(encoder->input);
    if (encoder->dump != NULL && fclose(encoder->dump) != 0)
    {
        perror("save codestreams");
        return 0;
    }
    return 1;
}

static void draw_bars(svt_jpeg_xs_image_buffer_t *image, const video_format *format, uint32_t frame)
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

/* Loads frame i and hands it to SVT-JPEG-XS, whose own threads encode it while this one sends. */
static int start_encoding(frame_encoder *encoder, const video_format *format, uint32_t i)
{
    svt_jpeg_xs_frame_t *frame = &encoder->frames[i % ENCODER_FRAMES];
    if (encoder->input == NULL)
        draw_bars(&frame->image, format, i);
    else
        /* SVT-JPEG-XS reads native 16-bit words, which match yuv422p10le on the little-endian hosts
         * this example targets. */
        for (size_t plane = 0; plane < 3; ++plane)
            if (fread(frame->image.data_yuv[plane], 1, frame->image.alloc_size[plane],
                      encoder->input) != frame->image.alloc_size[plane])
            {
                fprintf(stderr, "cannot read raw frame %" PRIu32 "\n", i);
                return 0;
            }
    if (svt_jpeg_xs_encoder_send_picture(&encoder->api, frame, 1) != SvtJxsErrorNone)
    {
        fprintf(stderr, "SVT-JPEG-XS refused frame %" PRIu32 "\n", i);
        return 0;
    }
    return 1;
}

/* Waits for the frame started first, and puts the RFC 9134 boxes in front of its codestream. */
static int finish_encoding(frame_encoder *encoder, const jxsv_picture_segment_metadata *boxes,
                           size_t *picture_size)
{
    svt_jpeg_xs_frame_t encoded;
    SvtJxsErrorType_t err = svt_jpeg_xs_encoder_get_packet(&encoder->api, &encoded, 1);
    if (err != SvtJxsErrorNone)
    {
        fprintf(stderr, "SVT-JPEG-XS could not encode a frame (0x%x)\n", (unsigned)err);
        return 0;
    }
    const uint8_t *codestream = encoded.bitstream.buffer;
    size_t size = encoded.bitstream.used_size;
    if (encoder->dump != NULL && fwrite(codestream, 1, size, encoder->dump) != size)
    {
        perror("save codestreams");
        return 0;
    }
    jxsv_status status = jxsv_picture_segment_build(boxes, codestream, size, encoder->picture,
                                                    encoder->picture_capacity, picture_size);
    if (status != JXSV_STATUS_OK)
    {
        fprintf(stderr, "cannot build a JPEG XS picture (%d)\n", (int)status);
        return 0;
    }
    return 1;
}

/* Sleeps until the deadline and returns the time at which it woke. */
static int64_t wait_until(int64_t deadline)
{
    for (;;)
    {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        int64_t now_ns = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
        int64_t left = deadline - now_ns;
        if (left <= 0)
            return now_ns;
        nanosleep(&(struct timespec){(time_t)(left / 1000000000), (long)(left % 1000000000)}, NULL);
    }
}

static int send_picture(int udp, jxsv_packetizer *packetizer, const uint8_t *picture, size_t size,
                        rtp_header *header, packet_schedule *schedule)
{
    const jxsv_frame frame = {{picture, NULL}, {size, 0}};
    size_t packets;
    jxsv_status status = jxsv_packetizer_begin_frame(packetizer, &frame);
    if (status == JXSV_STATUS_OK)
        status = jxsv_packetizer_frame_packets(packetizer, &packets);

    jxsv_packetizer_packet payload;
    for (size_t i = 0; status == JXSV_STATUS_OK &&
                       (status = jxsv_packetizer_next(packetizer, &payload)) == JXSV_STATUS_OK;
         ++i)
    {
        uint8_t rtp[RTP_FIXED_HEADER_SIZE];
        size_t rtp_size;
        header->marker = payload.marker;
        if (rtp_header_write(header, rtp, sizeof(rtp), &rtp_size) != RTP_STATUS_OK)
        {
            fprintf(stderr, "cannot write RTP header\n");
            return 0;
        }
        ++header->sequence_number;

        if (i % BURST_PACKETS == 0)
        {
            /* Lost time is made up at 1.1 times the packet rate, at which the network model of
             * SMPTE ST 2110-21 drains, and not by sending the backlog at once. A sender that is
             * more than a quarter frame behind puts the frame rate first. */
            int64_t catch_up = frame_period_ns * BURST_PACKETS * 10 / 11 / (int64_t)packets;
            int64_t ideal = schedule->frame_start + frame_period_ns * (int64_t)i / (int64_t)packets;
            int64_t due = schedule->next_burst;
            if (due < ideal)
                due = ideal;
            if (due > ideal + frame_period_ns / 4)
                due = ideal + frame_period_ns / 4;
            int64_t late = wait_until(due) - due;
            /* Every sleep ends a little late, which the next bursts may make up at once. */
            schedule->next_burst = due + catch_up + (late > 2 * catch_up ? late - 2 * catch_up : 0);
            /* After a real stall, move the schedule. */
            if (late >= frame_period_ns / 2)
                schedule->frame_start += late;
        }

        /* The kernel joins the three parts, so the payload needs no copy here. */
        const struct iovec parts[] = {{rtp, rtp_size},
                                      {payload.payload_header, JXSV_PAYLOAD_HEADER_SIZE},
                                      {(void *)(uintptr_t)payload.data, payload.data_size}};
        /* A connected socket reports an earlier ICMP port unreachable here. Keep streaming so that
         * the receiver can start or restart at any time. */
        if (writev(udp, parts, 3) < 0 && errno != ECONNREFUSED)
        {
            perror("send RTP packet");
            return 0;
        }
    }
    if (status != JXSV_STATUS_DONE)
    {
        fprintf(stderr, "cannot packetize a JPEG XS picture (%d)\n", (int)status);
        return 0;
    }
    schedule->frame_start += frame_period_ns;
    return 1;
}

static int send_stream(int udp, frame_encoder *encoder, const stream_description *stream,
                       const video_format *format, uint32_t frames, rtp_header *header)
{
    const size_t data_bytes = PAYLOAD_BYTES - JXSV_PAYLOAD_HEADER_SIZE;
    jxsv_stream_config config = stream->config;
    config.maximum_picture_size = encoder->picture_capacity;
    config.maximum_packets = (encoder->picture_capacity + data_bytes - 1u) / data_bytes;
    jxsv_packetizer packetizer;
    if (jxsv_packetizer_init(&packetizer, &config, NULL, 0) != JXSV_STATUS_OK)
    {
        fprintf(stderr, "cannot initialize JPEG XS packetizer\n");
        return 0;
    }

    /* The first frame gets one frame period to encode. */
    packet_schedule schedule = {.frame_start = wait_until(0) + frame_period_ns};
    if (!start_encoding(encoder, format, 0))
        return 0;
    for (uint32_t i = 0; i < frames; ++i)
    {
        size_t picture_size;
        if (!finish_encoding(encoder, &stream->boxes, &picture_size) ||
            (i + 1u < frames && !start_encoding(encoder, format, i + 1u)) ||
            !send_picture(udp, &packetizer, encoder->picture, picture_size, header, &schedule))
            return 0;
        header->timestamp += RTP_CLOCK / FPS;
    }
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
                "[--frames N] [--codestreams FILE] [--sdp-only]\n",
                argv[0]);
        return EXIT_FAILURE;
    }

    stream_description stream;
    struct in_addr source;
    struct
    {
        uint64_t session;
        uint32_t ssrc, timestamp, sequence;
    } random;
    if (!describe_stream(options.format, &stream))
        return EXIT_FAILURE;
    int udp = open_socket(&options, &source);
    if (udp < 0)
        return EXIT_FAILURE;
    if (getentropy(&random, sizeof(random)) < 0 ||
        !print_sdp(&stream.sdp, &options, source, random.session))
    {
        fprintf(stderr, "cannot write the SDP\n");
        return EXIT_FAILURE;
    }
    if (options.sdp_only)
        return EXIT_SUCCESS;

    frame_encoder encoder = {0};
    if (options.input_path != NULL &&
        (encoder.input = open_input(options.input_path, options.format, &options.frames)) == NULL)
        return EXIT_FAILURE;
    if (options.frames == 0)
        options.frames = FPS;
    if (options.dump_path != NULL && (encoder.dump = fopen(options.dump_path, "wb")) == NULL)
    {
        perror(options.dump_path);
        return EXIT_FAILURE;
    }

    /* RFC 3550 section 5.1 asks for a random SSRC, first timestamp, and first sequence number. */
    rtp_header header = {.payload_type = PAYLOAD_TYPE,
                         .sequence_number = (uint16_t)random.sequence,
                         .timestamp = random.timestamp,
                         .ssrc = random.ssrc};
    int sent = open_encoder(&encoder, &stream);
    if (!sent)
        fprintf(stderr, "cannot open the SVT-JPEG-XS encoder\n");
    else
        sent = send_stream(udp, &encoder, &stream, options.format, options.frames, &header);
    int saved = close_encoder(&encoder);
    close(udp);
    return sent && saved ? EXIT_SUCCESS : EXIT_FAILURE;
}
