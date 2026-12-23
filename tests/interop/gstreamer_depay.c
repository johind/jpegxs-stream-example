#include <gio/gio.h>
#include <glib/gstdio.h>
#include <gst/app/gstappsink.h>
#include <gst/sdp/gstsdpmessage.h>
#include <stdlib.h>
#include <string.h>

static GstCaps *read_sender_sdp(const char *sender, char *endpoint, gint port, GError **error)
{
    gchar *sdp_args[] = {(gchar *)sender, "--to",       endpoint, "--format",
                         "180p50",        "--sdp-only", NULL};
    gchar *text = NULL;
    gint status;
    GstSDPMessage *sdp = NULL;
    GstCaps *caps = NULL;
    if (!g_spawn_sync(NULL, sdp_args, NULL, 0, NULL, NULL, &text, NULL, &status, error) ||
        !g_spawn_check_wait_status(status, error) ||
        gst_sdp_message_new_from_text(text, &sdp) != GST_SDP_OK ||
        gst_sdp_message_medias_len(sdp) != 1)
        goto done;

    const GstSDPConnection *connection = gst_sdp_message_get_connection(sdp);
    const GstSDPMedia *media = gst_sdp_message_get_media(sdp, 0);
    if (connection == NULL || g_strcmp0(connection->address, "127.0.0.1") != 0 ||
        g_strcmp0(gst_sdp_media_get_media(media), "video") != 0 ||
        g_strcmp0(gst_sdp_media_get_proto(media), "RTP/AVP") != 0 ||
        gst_sdp_media_get_port(media) != (guint)port || gst_sdp_media_formats_len(media) != 1 ||
        g_strcmp0(gst_sdp_media_get_format(media, 0), "96") != 0)
        goto done;

    caps = gst_sdp_media_get_caps_from_media(media, 96);
    if (caps != NULL)
    {
        GstStructure *rtp = gst_caps_get_structure(caps, 0);
        gint clock_rate;
        if (!gst_structure_get_int(rtp, "clock-rate", &clock_rate) || clock_rate != 90000 ||
            g_strcmp0(gst_structure_get_string(rtp, "encoding-name"), "JXSV") != 0 ||
            g_strcmp0(gst_structure_get_string(rtp, "packetmode"), "0") != 0 ||
            g_strcmp0(gst_structure_get_string(rtp, "transmode"), "1") != 0 ||
            g_strcmp0(gst_structure_get_string(rtp, "width"), "320") != 0 ||
            g_strcmp0(gst_structure_get_string(rtp, "height"), "180") != 0)
            gst_clear_caps(&caps);
        else
            gst_structure_set_name(rtp, "application/x-rtp");
    }

done:
    if (sdp != NULL)
        gst_sdp_message_free(sdp);
    g_free(text);
    return caps;
}

static GSocket *bind_loopback(gint *port, GError **error)
{
    GSocket *socket =
        g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_DATAGRAM, G_SOCKET_PROTOCOL_UDP, error);
    if (socket == NULL)
        return NULL;
    GInetAddress *address = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
    GSocketAddress *requested = g_inet_socket_address_new(address, 0);
    gboolean ok = g_socket_bind(socket, requested, FALSE, error);
    g_object_unref(requested);
    g_object_unref(address);
    GSocketAddress *bound = ok ? g_socket_get_local_address(socket, error) : NULL;
    if (bound == NULL)
    {
        g_object_unref(socket);
        return NULL;
    }
    *port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound));
    g_object_unref(bound);
    return socket;
}

int main(int argc, char **argv)
{
    GError *error = NULL;
    gchar *tmp_dir = NULL;
    gchar *dump = NULL;
    gchar *expected = NULL;
    gsize expected_size;
    GstElement *pipeline = NULL;
    GstElement *source = NULL;
    GstElement *sink = NULL;
    GSocket *socket = NULL;
    int status = EXIT_FAILURE;

    if (argc != 2)
    {
        g_printerr("usage: %s JXS-SEND\n", argv[0]);
        return EXIT_FAILURE;
    }
    const unsigned frames = 3;
    tmp_dir = g_dir_make_tmp("jxs-interop-XXXXXX", &error);
    if (tmp_dir == NULL)
        goto done;
    dump = g_build_filename(tmp_dir, "encoder-output.jxs", NULL);

    gst_init(NULL, NULL);
    pipeline = gst_parse_launch("udpsrc name=source ! rtpjxsvdepay ! "
                                "appsink name=sink sync=false async=false",
                                &error);
    if (pipeline == NULL || error != NULL)
        goto done;

    source = gst_bin_get_by_name(GST_BIN(pipeline), "source");
    sink = gst_bin_get_by_name(GST_BIN(pipeline), "sink");
    /* Reserve the port before asking for SDP, and set caps before the pipeline starts. */
    gint port = 0;
    socket = bind_loopback(&port, &error);
    if (socket == NULL)
        goto done;
    gchar endpoint[22], frame_count[12];
    g_snprintf(endpoint, sizeof(endpoint), "127.0.0.1:%d", port);
    GstCaps *caps = read_sender_sdp(argv[1], endpoint, port, &error);
    if (caps == NULL)
    {
        g_printerr("GStreamer did not get the expected JPEG XS RTP caps from the sender's SDP\n");
        goto done;
    }
    g_object_set(source, "caps", caps, "socket", socket, NULL);
    gst_caps_unref(caps);
    GstState state = GST_STATE_NULL;
    if (gst_element_set_state(pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE ||
        gst_element_get_state(pipeline, &state, NULL, 5 * GST_SECOND) == GST_STATE_CHANGE_FAILURE ||
        state != GST_STATE_PLAYING)
    {
        g_printerr("could not start the GStreamer receiver\n");
        goto done;
    }
    g_snprintf(frame_count, sizeof(frame_count), "%u", frames);
    gchar *example_sender[] = {argv[1],    "--to",      endpoint,        "--format", "180p50",
                               "--frames", frame_count, "--codestreams", dump,       NULL};
    gint sender_status;
    if (!g_spawn_sync(NULL, example_sender, NULL, 0, NULL, NULL, NULL, NULL, &sender_status,
                      &error) ||
        !g_spawn_check_wait_status(sender_status, &error))
        goto done;

    if (!g_file_get_contents(dump, &expected, &expected_size, &error))
        goto done;
    if (expected_size == 0u || expected_size % frames != 0u)
    {
        g_printerr("invalid reference size for %u frames\n", frames);
        goto done;
    }
    /* The example encoder uses a fixed codestream size per frame. */
    gsize frame_size = expected_size / frames;
    for (unsigned i = 0; i < frames; ++i)
    {
        const gchar *frame = expected + i * frame_size;
        if (i > 0 && memcmp(frame, frame - frame_size, frame_size) == 0)
        {
            g_printerr("reference frames %u and %u are identical\n", i - 1, i);
            goto done;
        }

        GstSample *sample = gst_app_sink_try_pull_sample(GST_APP_SINK(sink), 5 * GST_SECOND);
        if (sample == NULL)
        {
            GstBus *bus = gst_element_get_bus(pipeline);
            GstMessage *message = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR);
            if (message != NULL)
            {
                gst_message_parse_error(message, &error, NULL);
                gst_message_unref(message);
            }
            gst_object_unref(bus);
            g_printerr("GStreamer did not recover frame %u\n", i);
            goto done;
        }
        GstBuffer *buffer = gst_sample_get_buffer(sample);
        GstMapInfo recovered;
        if (!gst_buffer_map(buffer, &recovered, GST_MAP_READ))
        {
            gst_sample_unref(sample);
            g_printerr("could not read the recovered codestream\n");
            goto done;
        }
        gboolean match =
            recovered.size == frame_size && memcmp(recovered.data, frame, frame_size) == 0;
        gst_buffer_unmap(buffer, &recovered);
        gst_sample_unref(sample);
        if (!match)
        {
            g_printerr("codestream differs at frame %u\n", i);
            goto done;
        }
    }
    GstSample *extra = gst_app_sink_try_pull_sample(GST_APP_SINK(sink), 100 * GST_MSECOND);
    if (extra != NULL)
    {
        gst_sample_unref(extra);
        g_printerr("GStreamer recovered more than %u frames\n", frames);
        goto done;
    }
    status = EXIT_SUCCESS;

done:
    if (error != NULL)
        g_printerr("%s\n", error->message);
    if (pipeline != NULL)
        gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_clear_object(&sink);
    gst_clear_object(&source);
    gst_clear_object(&pipeline);
    g_clear_object(&socket);
    g_clear_error(&error);
    if (dump != NULL)
        g_remove(dump);
    if (tmp_dir != NULL)
        g_rmdir(tmp_dir);
    g_free(dump);
    g_free(tmp_dir);
    g_free(expected);
    return status;
}
