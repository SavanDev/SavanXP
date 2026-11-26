#include "audiod_sys.h"
#include <stdlib.h>
#include "audio/audiod_protocol.h"
#include "audio/jack_policy.h"
#include "audio/preferences.h"

/*
 * audiod is the single PCM writer and mixes each application's stereo stream.
 * SUN and rebuilt POSIX clients use the native audiod port; legacy POSIX
 * clients retain UDP when available. The native port reserves the service
 * name before acquiring the device and makes duplicate startup harmless even
 * on a machine without a network driver. Master gain remains in the kernel.
 * init starts the service before windowd and restarts it after a serving crash.
 * A SUN program: its system calls are SXN, through audiod_sys.h.
 * `audiod --selftest` checks exact mixed samples and a real device write.
 */

#define AUDIOD_MAX_STREAMS SAVANXP_AUDIOD_MAX_STREAMS
#define AUDIOD_CAPTURE_FIFO_FRAMES 4096u
#define AUDIOD_FIFO_FRAMES 4800u /* 100 ms a 48 kHz */
/* Two different times that used to be one. Expiry is the stream's ENTRY:
 * silent for a long while, its slot is freed. PLC is something else: it covers
 * an instant of jitter by repeating the last frame. Stretching it to the whole
 * expiry left half a second of plateau after the client went away -- with the
 * client dead, nobody asked for that audio. */
#define AUDIOD_STREAM_EXPIRY_MS 500u
#define AUDIOD_PLC_MS 50u
#define AUDIOD_RENDER_PERIOD_MS 10u
#define AUDIOD_MAX_RENDER_FRAMES 4800u
#define AUDIOD_ACQUIRE_RETRY_MS 500u
#define AUDIOD_STATS_PERIOD_MS 30000u

struct audiod_stream {
    int used;
    uint16_t port;
    uint32_t rate_hz;
    uint8_t volume; /* 0..100, initially 100 */
    uint8_t muted;
    uint32_t id;
    uint16_t peak_left, peak_right;
    uint64_t peak_ms;
    char name[SAVANXP_AUDIOD_NAME_BYTES];
    struct savanxp_audio_application_key key;
    int key_valid;
    uint32_t last_sequence;
    int has_sequence;
    uint64_t last_ms; /* last time the stream was heard from (audio or DECLARE) */
    uint64_t last_audio_ms; /* last datagram with samples: drives the PLC */
    /* Ring of s16 stereo: head consumes, tail produces. No memmoves: under
     * TCG a shift per frame would burn the CPU for nothing. */
    int16_t fifo[AUDIOD_FIFO_FRAMES * 2u];
    size_t fifo_head;
    size_t fifo_frames;
    /* Last raw frame for PLC. Apply current gain/mute when concealing too,
     * so a control change takes effect without waiting for another packet.
     * has_last stays clear until the first frame is played. */
    int16_t last_left;
    int16_t last_right;
    int has_last;
    uint64_t received;
    uint64_t lost;
    uint64_t underruns;
};

static struct audiod_stream g_streams[AUDIOD_MAX_STREAMS];

/* SUN clients have no sockets: they connect to the native port
 * SAVANXP_AUDIOD_PORT_NAME and write fixed-size records on a pipe
 * (audio/audiod_protocol.h). Each connection is a stream numbered by its
 * slot, below every port UDP hands out. */
struct audiod_native_client {
    int used;
    long read_handle; /* client -> daemon */
    long write_handle; /* daemon -> client: control replies or capture PCM */
    int capturing;
    uint64_t capture_frame, capture_first;
    uint32_t capture_head, capture_frames;
    int capture_error;
    uint32_t uid, pid, flush_id;
    uint64_t flush_generation;
    int identity_valid;
    char image[32], role[32];
    int16_t capture_fifo[AUDIOD_CAPTURE_FIFO_FRAMES*2];
};

static struct audiod_native_client g_native[SAVANXP_AUDIOD_NATIVE_SLOTS];
static long g_native_port = -1;
static long g_audio_fd = -1;
static uint32_t g_capture_users;
static struct savanxp_audio_info g_capture_info;
static struct savanxp_jack_policy g_jack_policy;
static int32_t g_jack_error;
static uint64_t g_next_jack_ms;
#include "audiod_preferences_service.h"
static uint32_t g_next_stream_id = 1;
static uint16_t g_peak_left, g_peak_right;
static uint64_t g_peak_ms;
static uint32_t g_device_rate_hz;
static uint64_t g_dropped_packets;
static uint64_t g_mismatch_packets;
static uint64_t g_last_stats_ms;

static void audiod_log_stats(uint64_t now_ms, int force)
{
    size_t index;
    int active = 0;

    if (!force && now_ms - g_last_stats_ms < AUDIOD_STATS_PERIOD_MS)
    {
        return;
    }
    g_last_stats_ms = now_ms;
    for (index = 0; index < AUDIOD_MAX_STREAMS; ++index)
    {
        if (g_streams[index].used)
        {
            ++active;
        }
    }
    if (active == 0 && g_dropped_packets == 0 && g_mismatch_packets == 0 && !force)
    {
        return;
    }
    audiod_print("audiod: streams=%d dropped=%llu mismatch=%llu\n",
            active,
            (unsigned long long)g_dropped_packets,
            (unsigned long long)g_mismatch_packets);
    for (index = 0; index < AUDIOD_MAX_STREAMS; ++index)
    {
        if (g_streams[index].used)
        {
            audiod_print("audiod: port=%u lost=%llu underruns=%llu\n",
                    (unsigned int)g_streams[index].port,
                    (unsigned long long)g_streams[index].lost,
                    (unsigned long long)g_streams[index].underruns);
        }
    }
}

static struct audiod_stream* audiod_find_stream(uint16_t port)
{
    size_t index;

    for (index = 0; index < AUDIOD_MAX_STREAMS; ++index)
    {
        if (g_streams[index].used && g_streams[index].port == port)
        {
            return &g_streams[index];
        }
    }
    return 0;
}

static struct audiod_stream* audiod_register_stream(uint16_t port, uint32_t rate_hz, uint64_t now_ms)
{
    size_t index;

    for (index = 0; index < AUDIOD_MAX_STREAMS; ++index)
    {
        if (!g_streams[index].used)
        {
            struct audiod_stream* stream = &g_streams[index];
            memset(stream, 0, sizeof(*stream));
            stream->used = 1;
            stream->port = port;
            stream->rate_hz = rate_hz;
            stream->volume = 100;
            stream->id = g_next_stream_id++;
            if (!g_next_stream_id) g_next_stream_id = 1;
            stream->last_ms = now_ms;
            stream->last_audio_ms = now_ms;
            if (port >= SAVANXP_AUDIOD_NATIVE_FIRST_PORT && port < SAVANXP_AUDIOD_NATIVE_FIRST_PORT+SAVANXP_AUDIOD_NATIVE_SLOTS)
                audiod_copy_name(stream->name,g_native[port-SAVANXP_AUDIOD_NATIVE_FIRST_PORT].role);
            audiod_preferences_attach(stream);
            audiod_print("audiod: client on port %u (%u Hz)\n", (unsigned int)port, rate_hz);
            return stream;
        }
    }
    return 0;
}

static void audiod_copy_name(char* out, const char* in)
{
    size_t index = 0;

    memset(out, 0, SAVANXP_AUDIOD_NAME_BYTES);
    if (in == 0)
    {
        return;
    }
    while (index + 1u < SAVANXP_AUDIOD_NAME_BYTES && in[index] != '\0')
    {
        out[index] = in[index];
        ++index;
    }
}

static int audiod_push_frames(
    struct audiod_stream* stream,
    const int16_t* frames,
    size_t frame_count)
{
    size_t room;
    size_t slot;

    if (frame_count == 0)
    {
        return 0;
    }
    if (frame_count > AUDIOD_FIFO_FRAMES)
    {
        /* More than the whole queue: keeping the freshest tail drops the
         * oldest, which is what is missed least live. */
        frames += (frame_count - AUDIOD_FIFO_FRAMES) * 2u;
        frame_count = AUDIOD_FIFO_FRAMES;
        ++stream->underruns;
    }
    room = AUDIOD_FIFO_FRAMES - stream->fifo_frames;
    if (frame_count > room)
    {
        /* Queue full: moving the head drops the oldest without moving memory. */
        size_t drop = frame_count - room;
        stream->fifo_head = (stream->fifo_head + drop) % AUDIOD_FIFO_FRAMES;
        stream->fifo_frames -= drop;
        ++stream->underruns;
    }
    slot = (stream->fifo_head + stream->fifo_frames) % AUDIOD_FIFO_FRAMES;
    if (slot + frame_count <= AUDIOD_FIFO_FRAMES)
    {
        memcpy(
            stream->fifo + slot * 2u,
            frames,
            frame_count * 2u * sizeof(int16_t));
    }
    else
    {
        size_t first = AUDIOD_FIFO_FRAMES - slot;
        memcpy(stream->fifo + slot * 2u, frames, first * 2u * sizeof(int16_t));
        memcpy(stream->fifo, frames + first * 2u, (frame_count - first) * 2u * sizeof(int16_t));
    }
    stream->fifo_frames += frame_count;
    return 0;
}

static void audiod_handle_audio(
    const unsigned char* data,
    size_t length,
    uint16_t source_port,
    uint64_t now_ms);
static void audiod_handle_declare(
    const unsigned char* data,
    size_t length,
    uint16_t source_port,
    uint64_t now_ms);
static void audiod_handle_set_volume(
    const unsigned char* data,
    size_t length,
    uint64_t now_ms);
typedef void (*audiod_reply_sink)(const struct savanxp_audiod_list_reply* reply, void* context);
static void audiod_handle_list(audiod_reply_sink sink, void* context);

/* Where a census goes when it was asked for over UDP. */
struct audiod_udp_reply {
    long sock_fd;
    const struct sxn_ipv4_endpoint* source;
};

static void audiod_send_udp_reply(const struct savanxp_audiod_list_reply* reply, void* context)
{
    const struct audiod_udp_reply* to = (const struct audiod_udp_reply*)context;
    (void)audiod_sendto(to->sock_fd, reply, sizeof(*reply), to->source);
}

static void audiod_handle_datagram(
    long sock_fd,
    const unsigned char* data,
    size_t length,
    const struct sxn_ipv4_endpoint* source,
    uint64_t now_ms)
{
    uint32_t magic = 0;

    if (length >= sizeof(magic))
    {
        memcpy(&magic, data, sizeof(magic));
    }
    if (magic == SAVANXP_AUDIOD_CONTROL_MAGIC)
    {
        uint16_t kind = 0;
        if (length >= sizeof(magic) + 2u + 2u)
        {
            memcpy(&kind, data + sizeof(magic) + 2u, sizeof(kind));
        }
        if (kind == SAVANXP_AUDIOD_DECLARE)
        {
            audiod_handle_declare(data, length, source->port, now_ms);
        }
        else if (kind == SAVANXP_AUDIOD_SET_VOLUME)
        {
            audiod_handle_set_volume(data, length, now_ms);
        }
        else if (kind == SAVANXP_AUDIOD_LIST)
        {
            struct audiod_udp_reply reply_to;
            reply_to.sock_fd = sock_fd;
            reply_to.source = source;
            audiod_handle_list(audiod_send_udp_reply, &reply_to);
        }
        else
        {
            ++g_mismatch_packets;
        }
        return;
    }
    audiod_handle_audio(data, length, source->port, now_ms);
}

static void audiod_handle_audio(
    const unsigned char* data,
    size_t length,
    uint16_t source_port,
    uint64_t now_ms)
{
    const struct savanxp_audiod_header* header;
    size_t frame_count;
    struct audiod_stream* stream;
    uint32_t gap;

    if (length < sizeof(*header))
    {
        ++g_dropped_packets;
        return;
    }
    header = (const struct savanxp_audiod_header*)data;
    frame_count = (length - sizeof(*header)) / 4u;
    if (header->magic != SAVANXP_AUDIOD_MAGIC || header->version != SAVANXP_AUDIOD_VERSION ||
        header->channels != 2 || header->sample_rate_hz != g_device_rate_hz || frame_count == 0)
    {
        ++g_mismatch_packets;
        return;
    }
    stream = audiod_find_stream(source_port);
    if (stream == 0)
    {
        stream = audiod_register_stream(source_port, header->sample_rate_hz, now_ms);
        if (stream == 0)
        {
            ++g_dropped_packets;
            return;
        }
    }
    if (stream->has_sequence)
    {
        gap = header->sequence - stream->last_sequence - 1u;
        if (gap != 0)
        {
            stream->lost += gap;
        }
    }
    stream->has_sequence = 1;
    stream->last_sequence = header->sequence;
    stream->last_ms = now_ms;
    stream->last_audio_ms = now_ms;
    stream->received += 1;
    (void)audiod_push_frames(stream, (const int16_t*)(data + sizeof(*header)), frame_count);
}

static void audiod_expire_streams(uint64_t now_ms)
{
    size_t index;

    for (index = 0; index < AUDIOD_MAX_STREAMS; ++index)
    {
        if (g_streams[index].used && now_ms - g_streams[index].last_ms > AUDIOD_STREAM_EXPIRY_MS)
        {
            audiod_print("audiod: client on port %u expired\n", (unsigned int)g_streams[index].port);
            memset(&g_streams[index], 0, sizeof(g_streams[index]));
        }
    }
}

static void audiod_handle_declare(
    const unsigned char* data,
    size_t length,
    uint16_t source_port,
    uint64_t now_ms)
{
    struct savanxp_audiod_declare declare;
    struct audiod_stream* stream;

    if (length < sizeof(declare))
    {
        ++g_dropped_packets;
        return;
    }
    memcpy(&declare, data, sizeof(declare));
    if (declare.version != SAVANXP_AUDIOD_CONTROL_VERSION ||
        declare.kind != SAVANXP_AUDIOD_DECLARE)
    {
        ++g_mismatch_packets;
        return;
    }
    declare.name[sizeof(declare.name) - 1u] = '\0';
    stream = audiod_find_stream(source_port);
    if (stream == 0)
    {
        stream = audiod_register_stream(source_port, g_device_rate_hz, now_ms);
        if (stream == 0)
        {
            ++g_dropped_packets;
            return;
        }
    }
    audiod_copy_name(stream->name, declare.name);
    if (source_port >= SAVANXP_AUDIOD_NATIVE_FIRST_PORT && source_port < SAVANXP_AUDIOD_NATIVE_FIRST_PORT+SAVANXP_AUDIOD_NATIVE_SLOTS)
        audiod_copy_name(g_native[source_port-SAVANXP_AUDIOD_NATIVE_FIRST_PORT].role,declare.name);
    audiod_preferences_attach(stream);
    stream->last_ms = now_ms;
}

static void audiod_handle_set_volume(
    const unsigned char* data,
    size_t length,
    uint64_t now_ms)
{
    struct savanxp_audiod_set_volume request;
    struct audiod_stream* stream;
    size_t index;

    (void)now_ms;
    if (length < sizeof(request))
    {
        ++g_dropped_packets;
        return;
    }
    memcpy(&request, data, sizeof(request));
    if (request.version != SAVANXP_AUDIOD_CONTROL_VERSION ||
        request.kind != SAVANXP_AUDIOD_SET_VOLUME || request.volume > 100)
    {
        ++g_mismatch_packets;
        return;
    }
    for (index = 0; index < AUDIOD_MAX_STREAMS; ++index)
    {
        if (g_streams[index].used && g_streams[index].port == request.target_port)
        {
            stream = &g_streams[index];
            if (!audiod_preferences_can_change(stream,request.volume,stream->muted)) return;
            stream->volume = request.volume;
            audiod_preferences_stream(stream);
            return;
        }
    }
    ++g_dropped_packets;
}

/* The census: one REPLY per live stream, or a single one with count 0 so
 * that an empty census still answers. `sink` delivers each reply the way the
 * question came in. */
static void audiod_handle_list(audiod_reply_sink sink, void* context)
{
    struct savanxp_audiod_list_reply reply;
    struct audiod_stream* snapshot[AUDIOD_MAX_STREAMS];
    size_t count = 0;
    size_t index;

    for (index = 0; index < AUDIOD_MAX_STREAMS; ++index)
    {
        if (g_streams[index].used)
        {
            snapshot[count++] = &g_streams[index];
        }
    }
    if (count == 0)
    {
        memset(&reply, 0, sizeof(reply));
        reply.magic = SAVANXP_AUDIOD_CONTROL_MAGIC;
        reply.version = SAVANXP_AUDIOD_CONTROL_VERSION;
        reply.kind = SAVANXP_AUDIOD_REPLY;
        sink(&reply, context);
        return;
    }
    for (index = 0; index < count; ++index)
    {
        memset(&reply, 0, sizeof(reply));
        reply.magic = SAVANXP_AUDIOD_CONTROL_MAGIC;
        reply.version = SAVANXP_AUDIOD_CONTROL_VERSION;
        reply.kind = SAVANXP_AUDIOD_REPLY;
        reply.count = (uint8_t)count;
        reply.index = (uint8_t)index;
        reply.port = snapshot[index]->port;
        reply.volume = snapshot[index]->volume;
        audiod_copy_name(reply.name, snapshot[index]->name);
        sink(&reply, context);
    }
}

/* --- Native clients ------------------------------------------------------ */

static void audiod_send_native_reply(const struct savanxp_audiod_list_reply* reply, void* context)
{
    const struct audiod_native_client* client = (const struct audiod_native_client*)context;
    struct savanxp_audiod_record record;

    memset(&record, 0, sizeof(record));
    record.magic = SAVANXP_AUDIOD_RECORD_MAGIC;
    record.length = (uint32_t)sizeof(*reply);
    memcpy(record.payload, reply, sizeof(*reply));
    /* Non-blocking and whole: a client that does not read its replies loses
     * them, it does not stall the mixer. */
    (void)sxn_write(client->write_handle, &record, sizeof(record));
}

static void audiod_close_native(struct audiod_native_client* client)
{
    if (client->capturing && g_capture_users) {
        --g_capture_users;
        if (!g_capture_users) (void)sxn_device_control(g_audio_fd,AUDIO_IOC_CAPTURE_STOP,0);
    }
    (void)sxn_close(client->read_handle);
    (void)sxn_close(client->write_handle);
    memset(client, 0, sizeof(*client));
}

/* Accept pending connections; clients beyond the native capacity see EOF.
 * Control and recording connections leave room beyond the eight mixer streams. */
static void audiod_accept_native(uint64_t now_ms)
{
    if (g_native_port < 0)
    {
        return;
    }
    while (sxn_wait_one(g_native_port, 0) == 0)
    {
        struct sxn_port_connection_ex connection;
        size_t slot;
        uint16_t port;
        struct audiod_stream* stale;

        if (sxn_port_accept_ex(g_native_port, &connection) < 0)
        {
            return;
        }
        for (slot = 0; slot < SAVANXP_AUDIOD_NATIVE_SLOTS && g_native[slot].used; ++slot)
        {
        }
        if (slot == SAVANXP_AUDIOD_NATIVE_SLOTS)
        {
            (void)sxn_close(connection.read_handle);
            (void)sxn_close(connection.write_handle);
            ++g_dropped_packets;
            continue;
        }
        (void)sxn_set_nonblocking(connection.read_handle, 1);
        (void)sxn_set_nonblocking(connection.write_handle, 1);
        g_native[slot].used = 1;
        g_native[slot].read_handle = connection.read_handle;
        g_native[slot].write_handle = connection.write_handle;
        {
            struct sxn_process_query process;
            g_native[slot].uid = connection.client.uid;
            g_native[slot].pid = connection.client_pid;
            if (audiod_process(connection.client_pid,&process) &&
                process.pid == connection.client_pid && process.name[0]) {
                audiod_copy_name(g_native[slot].image,process.name);
                g_native[slot].identity_valid = 1;
            }
        }
        port = (uint16_t)(SAVANXP_AUDIOD_NATIVE_FIRST_PORT + slot);
        /* A new client in an old slot starts a new stream, not the tail of
         * the last one's. */
        stale = audiod_find_stream(port);
        if (stale != 0)
        {
            memset(stale, 0, sizeof(*stale));
        }
        (void)now_ms;
        audiod_print("audiod: native client pid %u on stream %u\n", connection.client_pid, (unsigned int)port);
    }
}

/* One immutable census per native query; control-only connections do not
 * allocate entries in g_streams. Peaks hold for 100 ms independently of reads. */
static void audiod_handle_snapshot(struct audiod_native_client* client,
    const unsigned char* data, size_t length)
{
    struct savanxp_audiod_snapshot_query query;
    struct savanxp_audiod_snapshot snapshot;
    struct savanxp_audiod_record record;
    size_t i;
    if (length != sizeof(query)) return;
    memcpy(&query, data, sizeof(query));
    if (query.version != SAVANXP_AUDIOD_CONTROL_VERSION) return;
    memset(&snapshot, 0, sizeof(snapshot));
    snapshot.magic = SAVANXP_AUDIOD_CONTROL_MAGIC;
    snapshot.version = SAVANXP_AUDIOD_CONTROL_VERSION;
    snapshot.kind = SAVANXP_AUDIOD_SNAPSHOT_REPLY;
    snapshot.request_id = query.request_id;
    snapshot.peak_left = g_peak_left; snapshot.peak_right = g_peak_right;
    for (i = 0; i < AUDIOD_MAX_STREAMS; ++i) {
        const struct audiod_stream* stream = &g_streams[i];
        struct savanxp_audiod_stream_state* state;
        if (!stream->used) continue;
        state = &snapshot.streams[snapshot.count++];
        state->id = stream->id; state->port = stream->port;
        state->volume = stream->volume; state->muted = stream->muted;
        state->peak_left = stream->peak_left; state->peak_right = stream->peak_right;
        audiod_copy_name(state->name, stream->name);
        if (stream->port >= SAVANXP_AUDIOD_NATIVE_FIRST_PORT &&
            stream->port < SAVANXP_AUDIOD_NATIVE_FIRST_PORT + SAVANXP_AUDIOD_NATIVE_SLOTS &&
            g_native[stream->port - SAVANXP_AUDIOD_NATIVE_FIRST_PORT].used)
            state->pid = g_native[stream->port - SAVANXP_AUDIOD_NATIVE_FIRST_PORT].pid;
    }
    memset(&record, 0, sizeof(record));
    record.magic = SAVANXP_AUDIOD_RECORD_MAGIC;
    record.length = sizeof(snapshot);
    memcpy(record.payload, &snapshot, sizeof(snapshot));
    (void)sxn_write(client->write_handle, &record, sizeof(record));
}

static void audiod_handle_stream_control(const unsigned char* data, size_t length)
{
    struct savanxp_audiod_stream_control control;
    struct audiod_stream* stream;
    if (length != sizeof(control)) return;
    memcpy(&control, data, sizeof(control));
    if (control.version != SAVANXP_AUDIOD_CONTROL_VERSION ||
        (control.kind != SAVANXP_AUDIOD_STREAM_VOLUME && control.kind != SAVANXP_AUDIOD_STREAM_MUTED) ||
        control.value > (control.kind == SAVANXP_AUDIOD_STREAM_VOLUME ? 100 : 1)) return;
    stream = audiod_find_stream(control.port);
    if (!stream || stream->id != control.id) return;
    if (!audiod_preferences_can_change(stream,control.kind == SAVANXP_AUDIOD_STREAM_VOLUME ? control.value : stream->volume,
                                      control.kind == SAVANXP_AUDIOD_STREAM_MUTED ? control.value : stream->muted)) return;
    if (control.kind == SAVANXP_AUDIOD_STREAM_VOLUME) stream->volume = control.value;
    else stream->muted = control.value;
    stream->peak_left = stream->peak_right = 0;
    audiod_preferences_stream(stream);
}

static void audiod_capture_source_changed(void);

static void audiod_handle_endpoint(struct audiod_native_client* client,
                                   const unsigned char* data, size_t length)
{
    struct savanxp_audiod_endpoint_request request;
    struct savanxp_audiod_endpoint_reply reply = {0};
    struct savanxp_audio_endpoint_selection selection = {0};
    struct savanxp_audio_endpoint_query query = {0};
    struct savanxp_audiod_record record = {0};
    uint64_t previous_input = 0;
    if (length != sizeof(request)) return;
    memcpy(&request,data,sizeof(request));
    if (request.version != SAVANXP_AUDIOD_CONTROL_VERSION) return;
    if (request.direction == SAVANXP_AUDIO_CAPTURE) {
        for (query.index = 0; query.index < SAVANXP_AUDIO_MAX_ENDPOINTS; ++query.index) {
            if (sxn_device_control(g_audio_fd,AUDIO_IOC_GET_ENDPOINT,(unsigned long)(uintptr_t)&query) < 0) break;
            if ((query.endpoint.flags & (SAVANXP_AUDIO_CAPTURE|SAVANXP_AUDIO_SELECTED)) ==
                (SAVANXP_AUDIO_CAPTURE|SAVANXP_AUDIO_SELECTED)) { previous_input = query.endpoint.id; break; }
        }
    }
    selection.id = request.endpoint_id; selection.direction = request.direction;
    reply.magic = SAVANXP_AUDIOD_CONTROL_MAGIC;
    reply.version = SAVANXP_AUDIOD_CONTROL_VERSION;
    reply.kind = SAVANXP_AUDIOD_ENDPOINT_REPLY;
    reply.request_id = request.request_id; reply.direction = request.direction;
    /* This process owns playback. The kernel rejects another owner's capture
     * direction and rolls back a failed backend transition before returning. */
    reply.result = (int32_t)sxn_device_control(g_audio_fd,AUDIO_IOC_SELECT_ENDPOINT,
                                         (unsigned long)(uintptr_t)&selection);
    for (query.index = 0; query.index < SAVANXP_AUDIO_MAX_ENDPOINTS; ++query.index) {
        if (sxn_device_control(g_audio_fd,AUDIO_IOC_GET_ENDPOINT,(unsigned long)(uintptr_t)&query) < 0) break;
        if ((query.endpoint.flags & request.direction) && (query.endpoint.flags & SAVANXP_AUDIO_SELECTED)) {
            reply.endpoint_id = query.endpoint.id; break;
        }
    }
    if (!reply.result && request.direction == SAVANXP_AUDIO_CAPTURE && previous_input != request.endpoint_id)
        audiod_capture_source_changed();
    if (!reply.result && request.direction == SAVANXP_AUDIO_PLAYBACK) {
        g_jack_policy.enabled = 0; g_jack_error = 0;
    }
    if (!reply.result) audiod_preferences_route(reply.endpoint_id,request.direction);
    record.magic = SAVANXP_AUDIOD_RECORD_MAGIC; record.length = sizeof(reply);
    memcpy(record.payload,&reply,sizeof(reply));
    (void)sxn_write(client->write_handle,&record,sizeof(record));
}

static uint32_t audiod_inventory(struct savanxp_audio_endpoint* endpoints)
{
    struct savanxp_audio_endpoint_query query = {0};
    for (; query.index < SAVANXP_AUDIO_MAX_ENDPOINTS; ++query.index) {
        if (sxn_device_control(g_audio_fd,AUDIO_IOC_GET_ENDPOINT,(unsigned long)(uintptr_t)&query) < 0) break;
        endpoints[query.index] = query.endpoint;
    }
    return query.index;
}
static void audiod_handle_jack_policy(struct audiod_native_client* client,
                                     const unsigned char* data, size_t length)
{
    struct savanxp_audiod_jack_policy_request request;
    struct savanxp_audiod_jack_policy_reply reply = {0};
    struct savanxp_audiod_record record = {0};
    struct savanxp_audio_endpoint endpoints[SAVANXP_AUDIO_MAX_ENDPOINTS];
    struct savanxp_jack_policy candidate = {0};
    uint32_t count;
    if (length != sizeof(request)) return;
    memcpy(&request,data,sizeof(request));
    if (request.version != SAVANXP_AUDIOD_CONTROL_VERSION) return;
    count = audiod_inventory(endpoints);
    reply.supported = savanxp_jack_policy_enable(&candidate,endpoints,count) == 0;
    if (request.kind == SAVANXP_AUDIOD_JACK_POLICY_SET) {
        if (request.enabled > 1) reply.result = -SAVANXP_EINVAL;
        else if (request.enabled && !reply.supported) reply.result = -SAVANXP_ENODEV;
        else {
            if (request.enabled) g_jack_policy = candidate;
            else memset(&g_jack_policy,0,sizeof(g_jack_policy));
            g_jack_error = 0;
            audiod_preferences_policy();
        }
    }
    reply.magic = SAVANXP_AUDIOD_CONTROL_MAGIC; reply.version = SAVANXP_AUDIOD_CONTROL_VERSION;
    reply.kind = SAVANXP_AUDIOD_JACK_POLICY_REPLY; reply.request_id = request.request_id;
    reply.enabled = g_jack_policy.enabled; reply.last_error = g_jack_error;
    record.magic = SAVANXP_AUDIOD_RECORD_MAGIC; record.length = sizeof(reply);
    memcpy(record.payload,&reply,sizeof(reply));
    (void)sxn_write(client->write_handle,&record,sizeof(record));
}
static void audiod_poll_jacks(uint64_t now_ms)
{
    struct savanxp_audio_endpoint endpoints[SAVANXP_AUDIO_MAX_ENDPOINTS];
    struct savanxp_audio_endpoint_selection selection = {0};
    uint32_t count;
    if (!g_jack_policy.enabled || now_ms < g_next_jack_ms) return;
    g_next_jack_ms = now_ms + 250;
    count = audiod_inventory(endpoints);
    selection.id = savanxp_jack_policy_target(&g_jack_policy,endpoints,count);
    if (!selection.id) return;
    selection.direction = SAVANXP_AUDIO_PLAYBACK;
    g_jack_error = (int32_t)sxn_device_control(g_audio_fd,AUDIO_IOC_SELECT_ENDPOINT,
                                       (unsigned long)(uintptr_t)&selection);
}

static long audiod_capture_reply(struct audiod_native_client* client, uint32_t id, int result)
{
    struct savanxp_audiod_record record = {0};
    struct savanxp_audiod_capture_reply reply = {0};
    reply.magic = SAVANXP_AUDIOD_CONTROL_MAGIC; reply.version = SAVANXP_AUDIOD_CONTROL_VERSION;
    reply.kind = SAVANXP_AUDIOD_CAPTURE_REPLY; reply.request_id = id; reply.result = result;
    reply.rate_hz = g_capture_info.sample_rate_hz; reply.channels = g_capture_info.channels;
    reply.bits = g_capture_info.bits_per_sample; reply.period_bytes = g_capture_info.period_bytes;
    record.magic = SAVANXP_AUDIOD_RECORD_MAGIC; record.length = sizeof(reply);
    memcpy(record.payload,&reply,sizeof(reply));
    return sxn_write(client->write_handle,&record,sizeof(record));
}
static void audiod_capture_source_changed(void)
{
    size_t slot;
    for (slot = 0; slot < SAVANXP_AUDIOD_NATIVE_SLOTS; ++slot) {
        if (!g_native[slot].capturing) continue;
        g_native[slot].capturing = 0; g_native[slot].capture_frames = 0;
        g_native[slot].capture_error = -SAVANXP_EAGAIN;
    }
    g_capture_users = 0;
    (void)sxn_device_control(g_audio_fd,AUDIO_IOC_CAPTURE_STOP,0);
}

static void audiod_handle_capture(struct audiod_native_client* client, const unsigned char* data, size_t length)
{
    struct savanxp_audiod_capture_request request;
    int result = 0;
    if (length != sizeof(request)) return;
    memcpy(&request,data,sizeof(request));
    if (request.version != SAVANXP_AUDIOD_CONTROL_VERSION || request.reserved) return;
    if (request.kind == SAVANXP_AUDIOD_CAPTURE_START && !client->capturing) {
        result = (int)sxn_device_control(g_audio_fd,AUDIO_IOC_CAPTURE_GET_INFO,(unsigned long)(uintptr_t)&g_capture_info);
        if (!result && (!g_capture_info.period_bytes || g_capture_info.period_bytes > 4096 ||
            g_capture_info.channels != 2 || g_capture_info.bits_per_sample != 16 || g_capture_info.frame_bytes != 4))
            result = -SAVANXP_EIO;
        if (!result && !g_capture_users) result = (int)sxn_device_control(g_audio_fd,AUDIO_IOC_CAPTURE_START,0);
        if (!result) {
            client->capturing = 1; client->capture_frame = client->capture_first = 0;
            client->capture_head = client->capture_frames = 0; client->capture_error = 0;
            ++g_capture_users;
        }
    } else if (request.kind == SAVANXP_AUDIOD_CAPTURE_STOP && client->capturing) {
        client->capturing = 0; client->capture_frames = 0;
        if (g_capture_users) --g_capture_users;
        if (!g_capture_users) result = (int)sxn_device_control(g_audio_fd,AUDIO_IOC_CAPTURE_STOP,0);
    }
    audiod_capture_reply(client,request.request_id,result);
}
static void audiod_poll_capture(void)
{
    static int16_t samples[2048];
    unsigned int period;
    for (period = 0; g_capture_users && period < 4; ++period) {
        struct savanxp_audio_capture_read read = {(uint64_t)(uintptr_t)samples,g_capture_info.period_bytes,0};
        long result = sxn_device_control(g_audio_fd,AUDIO_IOC_CAPTURE_READ,(unsigned long)(uintptr_t)&read);
        size_t slot;
        if (result == -SAVANXP_EAGAIN) return;
        if (result < 0) {
            for (slot = 0; slot < SAVANXP_AUDIOD_NATIVE_SLOTS; ++slot) {
                if (!g_native[slot].capturing) continue;
                g_native[slot].capture_error = (int)result;
                g_native[slot].capturing = 0; g_native[slot].capture_frames = 0;
            }
            g_capture_users = 0;
            (void)sxn_device_control(g_audio_fd,AUDIO_IOC_CAPTURE_STOP,0);
            return;
        }
        for (slot = 0; slot < SAVANXP_AUDIOD_NATIVE_SLOTS; ++slot) {
            struct audiod_native_client* client = &g_native[slot];
            uint32_t frames = read.byte_count/4, i, tail;
            uint32_t drop = client->capture_frames+frames > AUDIOD_CAPTURE_FIFO_FRAMES ?
                client->capture_frames+frames-AUDIOD_CAPTURE_FIFO_FRAMES : 0;
            if (!client->used || !client->capturing) continue;
            // Drop the oldest unsent samples only on a real queue overflow.
            // Absolute frame indices expose that gap after already-sent data.
            client->capture_head = (client->capture_head+drop)%AUDIOD_CAPTURE_FIFO_FRAMES;
            client->capture_frames -= drop; client->capture_first += drop;
            tail = (client->capture_head+client->capture_frames)%AUDIOD_CAPTURE_FIFO_FRAMES;
            for (i = 0; i < frames; ++i) {
                uint32_t at = (tail+i)%AUDIOD_CAPTURE_FIFO_FRAMES;
                client->capture_fifo[at*2] = samples[i*2]; client->capture_fifo[at*2+1] = samples[i*2+1];
            }
            client->capture_frames += frames; client->capture_frame += frames;
        }
    }
}

static void audiod_flush_capture(void)
{
    size_t slot;
    for (slot = 0; slot < SAVANXP_AUDIOD_NATIVE_SLOTS; ++slot) {
        struct audiod_native_client* client = &g_native[slot];
        unsigned int records;
        if (!client->used) continue;
        if (client->capture_error) {
            long sent = audiod_capture_reply(client,0,client->capture_error);
            if (sent == SAVANXP_AUDIOD_RECORD_BYTES) client->capture_error = 0;
            else if (sent != -SAVANXP_EAGAIN) audiod_close_native(client);
            continue;
        }
        for (records = 0; client->capturing && client->capture_frames && records < 8; ++records) {
            struct savanxp_audiod_record record = {0};
            struct savanxp_audiod_capture_pcm header = {0};
            int16_t* pcm = (int16_t*)(record.payload+sizeof(header));
            uint32_t frames = client->capture_frames, i;
            long sent;
            if (frames > SAVANXP_AUDIOD_CAPTURE_MAX_FRAMES) frames = SAVANXP_AUDIOD_CAPTURE_MAX_FRAMES;
            header.magic = SAVANXP_AUDIOD_CONTROL_MAGIC; header.version = SAVANXP_AUDIOD_CONTROL_VERSION;
            header.kind = SAVANXP_AUDIOD_CAPTURE_PCM; header.frame_index = client->capture_first; header.frames = frames;
            record.magic = SAVANXP_AUDIOD_RECORD_MAGIC; record.length = sizeof(header)+frames*4;
            memcpy(record.payload,&header,sizeof(header));
            for (i = 0; i < frames; ++i) {
                uint32_t at = (client->capture_head+i)%AUDIOD_CAPTURE_FIFO_FRAMES;
                pcm[i*2] = client->capture_fifo[at*2]; pcm[i*2+1] = client->capture_fifo[at*2+1];
            }
            sent = sxn_write(client->write_handle,&record,sizeof(record));
            if (sent == -SAVANXP_EAGAIN) break;
            if (sent != sizeof(record)) { audiod_close_native(client); break; }
            client->capture_head = (client->capture_head+frames)%AUDIOD_CAPTURE_FIFO_FRAMES;
            client->capture_frames -= frames; client->capture_first += frames;
        }
    }
}

static void audiod_handle_native_datagram(
    struct audiod_native_client* client,
    const unsigned char* data,
    size_t length,
    uint16_t port,
    uint64_t now_ms)
{
    uint32_t magic = 0;
    uint16_t kind = 0;

    if (length >= sizeof(magic))
    {
        memcpy(&magic, data, sizeof(magic));
    }
    if (magic != SAVANXP_AUDIOD_CONTROL_MAGIC)
    {
        audiod_handle_audio(data, length, port, now_ms);
        return;
    }
    if (length >= sizeof(magic) + 2u + 2u)
    {
        memcpy(&kind, data + sizeof(magic) + 2u, sizeof(kind));
    }
    if (kind == SAVANXP_AUDIOD_DECLARE)
    {
        audiod_handle_declare(data, length, port, now_ms);
    }
    else if (kind == SAVANXP_AUDIOD_SET_VOLUME)
    {
        audiod_handle_set_volume(data, length, now_ms);
    }
    else if (kind == SAVANXP_AUDIOD_LIST)
    {
        audiod_handle_list(audiod_send_native_reply, client);
    }
    else if (kind == SAVANXP_AUDIOD_SNAPSHOT)
    {
        audiod_handle_snapshot(client, data, length);
    }
    else if (kind == SAVANXP_AUDIOD_SELECT_ENDPOINT)
    {
        audiod_handle_endpoint(client, data, length);
    }
    else if (kind == SAVANXP_AUDIOD_CAPTURE_START || kind == SAVANXP_AUDIOD_CAPTURE_STOP)
    {
        audiod_handle_capture(client, data, length);
    }
    else if (kind == SAVANXP_AUDIOD_PREFERENCE_QUERY || kind == SAVANXP_AUDIOD_PREFERENCE_FLUSH)
    {
        audiod_handle_preferences(client,data,length);
    }
    else if (kind == SAVANXP_AUDIOD_JACK_POLICY_QUERY || kind == SAVANXP_AUDIOD_JACK_POLICY_SET)
    {
        audiod_handle_jack_policy(client, data, length);
    }
    else if (kind == SAVANXP_AUDIOD_STREAM_VOLUME || kind == SAVANXP_AUDIOD_STREAM_MUTED)
    {
        audiod_handle_stream_control(data, length);
    }
    else
    {
        ++g_mismatch_packets;
    }
}

/* Reads every whole record waiting on every native connection. End of
 * stream, an error, or a record that is not one closes the connection: the
 * stream itself expires with its silence, like a UDP one. */
static void audiod_drain_native(uint64_t now_ms)
{
    size_t slot;

    for (slot = 0; slot < SAVANXP_AUDIOD_NATIVE_SLOTS; ++slot)
    {
        struct audiod_native_client* client = &g_native[slot];
        uint16_t port = (uint16_t)(SAVANXP_AUDIOD_NATIVE_FIRST_PORT + slot);
        unsigned int records = 0;

        // One pipe capacity per turn: a producer that refills concurrently
        // must not postpone rendering or the other clients indefinitely.
        while (client->used && records++ < 8)
        {
            struct savanxp_audiod_record record;
            long got = sxn_read(client->read_handle, &record, sizeof(record));

            if (got == -SAVANXP_EAGAIN)
            {
                break;
            }
            if (got != (long)sizeof(record) || record.magic != SAVANXP_AUDIOD_RECORD_MAGIC ||
                record.length > SAVANXP_AUDIOD_RECORD_PAYLOAD)
            {
                if (got > 0)
                {
                    ++g_mismatch_packets;
                }
                audiod_print("audiod: native stream %u closed\n", (unsigned int)port);
                audiod_close_native(client);
                break;
            }
            audiod_handle_native_datagram(client, record.payload, record.length, port, now_ms);
        }
    }
}

static int32_t audiod_soft_knee(int32_t mixed)
{
    /* The same knee as the SDK mixer (0.75 FS, 8:1): a sum of full-scale
     * submixes fits the same way a sum of voices does. */
    const int32_t knee = 24576;
    if (mixed > knee)
    {
        mixed = knee + (mixed - knee) / 8;
    }
    else if (mixed < -knee)
    {
        mixed = -knee + (mixed + knee) / 8;
    }
    if (mixed < -32768)
    {
        return -32768;
    }
    if (mixed > 32767)
    {
        return 32767;
    }
    return mixed;
}

static void audiod_peak(uint16_t* peak, int32_t sample)
{
    uint32_t magnitude = (uint32_t)(sample < 0 ? -sample : sample);
    if (magnitude > *peak) *peak = (uint16_t)magnitude;
}

static size_t audiod_render(int16_t* out, size_t frame_count, uint64_t now_ms)
{
    size_t frame, index;
    if (now_ms - g_peak_ms >= 100) {
        g_peak_left = g_peak_right = 0; g_peak_ms = now_ms;
    }
    for (index = 0; index < AUDIOD_MAX_STREAMS; ++index) {
        struct audiod_stream* stream = &g_streams[index];
        if (now_ms - stream->peak_ms >= 100) {
            stream->peak_left = stream->peak_right = 0; stream->peak_ms = now_ms;
        }
    }
    for (frame = 0; frame < frame_count; ++frame) {
        int32_t left = 0, right = 0;
        for (index = 0; index < AUDIOD_MAX_STREAMS; ++index) {
            struct audiod_stream* stream = &g_streams[index];
            int32_t sample_left = 0, sample_right = 0;
            if (!stream->used) continue;
            if (stream->fifo_frames == 0) {
                /* Conceal briefly from the raw last frame, under current gain. */
                ++stream->underruns;
                if (stream->has_last && now_ms - stream->last_audio_ms <= AUDIOD_PLC_MS) {
                    sample_left = stream->last_left; sample_right = stream->last_right;
                }
            } else {
                sample_left = stream->fifo[stream->fifo_head * 2u];
                sample_right = stream->fifo[stream->fifo_head * 2u + 1u];
                stream->last_left = (int16_t)sample_left; stream->last_right = (int16_t)sample_right;
                stream->has_last = 1;
                stream->fifo_head = (stream->fifo_head + 1u) % AUDIOD_FIFO_FRAMES;
                --stream->fifo_frames;
            }
            sample_left = stream->muted ? 0 : sample_left * stream->volume / 100;
            sample_right = stream->muted ? 0 : sample_right * stream->volume / 100;
            audiod_peak(&stream->peak_left, sample_left); audiod_peak(&stream->peak_right, sample_right);
            left += sample_left; right += sample_right;
        }
        out[frame * 2u] = (int16_t)audiod_soft_knee(left);
        out[frame * 2u + 1u] = (int16_t)audiod_soft_knee(right);
        audiod_peak(&g_peak_left, out[frame * 2u]); audiod_peak(&g_peak_right, out[frame * 2u + 1u]);
    }
    return frame_count;
}

static long audiod_open_socket(void)
{
    struct sxn_ipv4_endpoint address;
    long fd = sxn_socket_create(SXN_SOCKET_UDP);
    if (fd < 0)
    {
        return fd;
    }
    address.ipv4 = SAVANXP_AUDIOD_HOST_IPV4;
    address.port = SAVANXP_AUDIOD_PORT;
    address.reserved = 0;
    {
        long bound = sxn_socket_bind(fd, &address);
        if (bound < 0)
        {
            sxn_close(fd);
            return bound;
        }
    }
    /* A SUN socket never blocks: the loop drains what is there and paces
     * rendering by the clock. */
    return fd;
}

/* UDP is optional. Verify its loopback before advertising that transport. */
static int audiod_check_loopback(long fd)
{
    struct sxn_ipv4_endpoint address;
    struct sxn_ipv4_endpoint source;
    unsigned char probe[16];
    unsigned char reply[16];
    long sent;
    long got;

    address.ipv4 = SAVANXP_AUDIOD_HOST_IPV4;
    address.port = SAVANXP_AUDIOD_PORT;
    address.reserved = 0;
    memset(probe, 0xA5, sizeof(probe));
    sent = audiod_sendto(fd, probe, sizeof(probe), &address);
    if (sent != (long)sizeof(probe))
    {
        return -1;
    }
    got = audiod_recvfrom(fd, reply, sizeof(reply), &source, 500);
    if (got != (long)sizeof(reply) || memcmp(probe, reply, sizeof(probe)) != 0)
    {
        return -1;
    }
    return 0;
}

static int audiod_acquire_device(long fd, const struct savanxp_audio_info* info)
{
    unsigned char silence[4096];
    unsigned long waited = 0;

    memset(silence, 0, sizeof(silence));
    for (;;)
    {
        long written = sxn_write(fd, silence, info->period_bytes);
        if (written == (long)info->period_bytes)
        {
            return 0;
        }
        if (written != -(long)SAVANXP_EBUSY)
        {
            return -1;
        }
        if (waited == 0)
        {
            audiod_print("audiod: /dev/audio0 busy, waiting\n");
        }
        audiod_sleep_ms(AUDIOD_ACQUIRE_RETRY_MS);
        waited += AUDIOD_ACQUIRE_RETRY_MS;
        if ((waited % 30000u) == 0)
        {
            audiod_print("audiod: /dev/audio0 still busy\n");
        }
    }
}

/* init's control channel (docs/kernel/POWER.md#services), or -1 when audiod
 * was not started as a service. */
static long g_service_control = -1;

/* A shutdown, or init gone: save what is pending and leave. A record that is
 * not one this audiod knows is ignored. */
static void audiod_poll_control(void)
{
    struct savanxp_service_control request;
    long got;

    if (g_service_control < 0)
    {
        return;
    }
    got = sxn_read(g_service_control, &request, sizeof(request));
    if (got == -SAVANXP_EAGAIN ||
        (got > 0 && (got != (long)sizeof(request) || request.magic != SAVANXP_SERVICE_CONTROL_MAGIC ||
                     request.control != SAVANXP_SERVICE_CONTROL_SHUTDOWN)))
    {
        return;
    }
    audiod_print("audiod: stopping for the shutdown\n");
    audiod_preferences_finish(3000);
    audiod_preferences_stop_worker();
    exit(0);
}

static int audiod_serve(long sock_fd, long audio_fd)
{
    unsigned char datagram[SAVANXP_AUDIOD_MAX_DATAGRAM];
    struct sxn_ipv4_endpoint source;
    int16_t mixed[AUDIOD_MAX_RENDER_FRAMES * 2u];
    uint64_t last_render_ms = audiod_now_ms();
    uint64_t next_tick_ms = last_render_ms;

    for (;;)
    {
        long got;
        uint64_t now_ms = audiod_now_ms();
        uint64_t due_ms;
        size_t frames;
        size_t bytes;
        long written;

        while (sock_fd >= 0 && (got = audiod_recvfrom(
                    sock_fd, datagram, sizeof(datagram), &source, 0)) > 0)
        {
            audiod_handle_datagram(sock_fd, datagram, (size_t)got, &source, now_ms);
        }
        audiod_accept_native(now_ms);
        audiod_drain_native(now_ms);
        audiod_poll_jacks(now_ms);
        audiod_poll_capture();
        audiod_flush_capture();
        audiod_preferences_tick(now_ms);
        audiod_poll_control();
        audiod_expire_streams(now_ms);

        // Control operations and scheduling may consume part of a period.
        // Account for that time before rendering rather than one turn later.
        now_ms = audiod_now_ms();
        due_ms = now_ms > last_render_ms ? now_ms - last_render_ms : 0;
        frames = (size_t)((due_ms * (uint64_t)g_device_rate_hz) / 1000u);
        if (frames > AUDIOD_MAX_RENDER_FRAMES)
        {
            frames = AUDIOD_MAX_RENDER_FRAMES;
        }
        if (frames == 0)
        {
            if (next_tick_ms > now_ms)
            {
                audiod_sleep_ms((unsigned long)(next_tick_ms - now_ms));
            }
            else
            {
                audiod_sleep_ms(1);
            }
            next_tick_ms = audiod_now_ms() + AUDIOD_RENDER_PERIOD_MS;
            continue;
        }
        last_render_ms = now_ms;
        next_tick_ms = now_ms + AUDIOD_RENDER_PERIOD_MS;
        (void)audiod_render(mixed, frames, now_ms);
        bytes = frames * 4u;
        written = sxn_write(audio_fd, mixed, bytes);
        if (written != (long)bytes)
        {
            audiod_print("audiod: writing to the device failed (%s)\n", audiod_error(written));
        }
        audiod_log_stats(now_ms, 0);
    }
}

/* --- Selftest ------------------------------------------------------------ */

/* Two clients in the same process (two sockets = two ports = two streams),
 * phase-continuous square tones, a broken datagram in the middle, an exact
 * mix and a real write to the device. Skipped with no device or with another
 * audiod alive: the environment cannot test it. */
#define AUDIOD_SELFTEST_FRAMES 4800u
#define AUDIOD_SELFTEST_TONE_A_PERIOD 120u
#define AUDIOD_SELFTEST_TONE_B_PERIOD 80u

static int16_t audiod_selftest_tone(int which, size_t frame)
{
    unsigned int period =
        which == 0 ? AUDIOD_SELFTEST_TONE_A_PERIOD : AUDIOD_SELFTEST_TONE_B_PERIOD;
    int16_t level = which == 0 ? 8000 : 6000;
    return (frame % period) < period / 2u ? level : (int16_t)-level;
}

static int audiod_selftest_send_one(
    long fd,
    int which,
    uint32_t* sequence,
    size_t base_frame,
    size_t frame_count)
{
    unsigned char datagram[SAVANXP_AUDIOD_MAX_DATAGRAM];
    struct savanxp_audiod_header* header = (struct savanxp_audiod_header*)datagram;
    struct sxn_ipv4_endpoint address;
    size_t bytes;
    int16_t* out;
    size_t j;

    if (frame_count == 0 || frame_count > SAVANXP_AUDIOD_MAX_FRAMES)
    {
        return -1;
    }
    address.ipv4 = SAVANXP_AUDIOD_HOST_IPV4;
    address.port = SAVANXP_AUDIOD_PORT;
    address.reserved = 0;
    header->magic = SAVANXP_AUDIOD_MAGIC;
    header->version = SAVANXP_AUDIOD_VERSION;
    header->channels = 2;
    header->sample_rate_hz = g_device_rate_hz;
    header->sequence = (*sequence)++;
    out = (int16_t*)(datagram + sizeof(*header));
    for (j = 0; j < frame_count; ++j)
    {
        int16_t sample = audiod_selftest_tone(which, base_frame + j);
        out[j * 2u] = sample;
        out[j * 2u + 1u] = sample;
    }
    bytes = sizeof(*header) + frame_count * 4u;
    if (audiod_sendto(fd, datagram, bytes, &address) != (long)bytes)
    {
        return -1;
    }
    return 0;
}

/* What a census reply names, as a UDP client collects it. */
struct audiod_census_entry
{
    uint16_t port;
    uint8_t volume;
    char name[SAVANXP_AUDIOD_NAME_BYTES];
};

/* SET_VOLUME for the stream on `target_port`, sent over UDP as a legacy
 * client sends it. */
static long audiod_selftest_set_volume(long socket, uint16_t target_port, int volume)
{
    struct savanxp_audiod_set_volume request;
    struct sxn_ipv4_endpoint address;

    memset(&request, 0, sizeof(request));
    request.magic = SAVANXP_AUDIOD_CONTROL_MAGIC;
    request.version = SAVANXP_AUDIOD_CONTROL_VERSION;
    request.kind = SAVANXP_AUDIOD_SET_VOLUME;
    request.target_port = target_port;
    request.volume = (uint8_t)volume;
    address.ipv4 = SAVANXP_AUDIOD_HOST_IPV4;
    address.port = SAVANXP_AUDIOD_PORT;
    address.reserved = 0;
    return audiod_sendto(socket, &request, sizeof(request), &address) == (long)sizeof(request) ? 0 : -SAVANXP_EIO;
}

static int audiod_selftest(void)
{
    struct savanxp_audio_info info = {0};
    struct sxn_ipv4_endpoint address;
    long audio_fd;
    long sock_a = -1;
    long sock_b = -1;
    long daemon_fd = -1;
    int16_t mixed[AUDIOD_SELFTEST_FRAMES * 2u];
    unsigned char datagram[SAVANXP_AUDIOD_MAX_DATAGRAM];
    struct sxn_ipv4_endpoint source;
    uint32_t sequence_a = 0;
    uint32_t sequence_b = 0;
    size_t frame;
    int ok = 1;

    audio_fd = (long)audiod_audio_open();
    if (audio_fd < 0)
    {
        audiod_print("AUDIOD SELFTEST SKIP no device\n");
        return 0;
    }
    if (audiod_audio_get_info(audio_fd, &info) < 0 || info.sample_rate_hz == 0 ||
        info.channels != 2 || info.bits_per_sample != 16 || info.frame_bytes != 4)
    {
        audiod_print("AUDIOD SELFTEST SKIP formato inesperado\n");
        sxn_close((long)audio_fd);
        return 0;
    }
    g_device_rate_hz = info.sample_rate_hz;

    {
        /* PLC: rendering must not inject zeros when a stream speaks in
         * bursts; under jitter it repeats its last frame (after full scale,
         * before the master volume). */
        struct audiod_stream* ai = &g_streams[0];
        uint64_t plc_now = audiod_now_ms();
        int16_t out0[2] = {0,0};
        int16_t out1[2] = {0,0};
        int16_t out2[2] = {0,0};
        memset(g_streams, 0, sizeof(g_streams));
        memset(ai, 0, sizeof(*ai));
        ai->used = 1;
        ai->volume = 100;
        ai->fifo_head = 0;
        ai->fifo_frames = 1;
        ai->fifo[0] = 8000;
        ai->fifo[1] = -8000;
        ai->last_audio_ms = plc_now;
        (void)audiod_render(out0, 1, plc_now);
        ai->fifo_frames = 0;
        (void)audiod_render(out1, 1, plc_now);
        if (out0[0] != 8000 || out0[1] != -8000 || out1[0] != 8000 || out1[1] != -8000)
        {
            audiod_print("AUDIOD SELFTEST FAIL PLC (%d,%d -> %d,%d)\n",
                    out0[0], out0[1], out1[0], out1[1]);
            goto fail;
        }
        /* And the PLC has to END: past the jitter margin, a silent stream
         * comes out as silence instead of repeating its last frame. That was
         * the residue that kept sounding after an app closed. */
        (void)audiod_render(out2, 1, plc_now + AUDIOD_PLC_MS + 50u);
        if (out2[0] != 0 || out2[1] != 0)
        {
            audiod_print("AUDIOD SELFTEST FAIL long PLC (%d,%d)\n", out2[0], out2[1]);
            goto fail;
        }
        memset(g_streams, 0, sizeof(g_streams));
    }

    daemon_fd = audiod_open_socket();
    if (daemon_fd == -SAVANXP_EBUSY)
    {
        audiod_print("AUDIOD SELFTEST SKIP daemon running\n");
        sxn_close((long)audio_fd);
        return 0;
    }
    if (daemon_fd < 0)
    {
        audiod_print("AUDIOD SELFTEST FAIL could not listen\n");
        sxn_close((long)audio_fd);
        return 1;
    }
    sock_a = sxn_socket_create(SXN_SOCKET_UDP);
    sock_b = sxn_socket_create(SXN_SOCKET_UDP);
    if (sock_a < 0 || sock_b < 0)
    {
        audiod_print("AUDIOD SELFTEST FAIL no sockets\n");
        goto fail;
    }
    /* Interleaved by client and drained: 20 datagrams at once overflow the
     * socket's 16-slot queue, and in production the 10 ms drain avoids that
     * pattern. Here one datagram per side is sent, then drained. */
    {
        size_t sent_a = 0;
        size_t sent_b = 0;
        int failed = 0;
        while ((sent_a < AUDIOD_SELFTEST_FRAMES || sent_b < AUDIOD_SELFTEST_FRAMES) && !failed)
        {
            long got;
            if (sent_a < AUDIOD_SELFTEST_FRAMES)
            {
                size_t chunk = AUDIOD_SELFTEST_FRAMES - sent_a;
                if (chunk > SAVANXP_AUDIOD_MAX_FRAMES)
                {
                    chunk = SAVANXP_AUDIOD_MAX_FRAMES;
                }
                if (audiod_selftest_send_one(
                        sock_a, 0, &sequence_a, sent_a, chunk) < 0)
                {
                    failed = 1;
                }
                sent_a += chunk;
            }
            if (!failed && sent_b < AUDIOD_SELFTEST_FRAMES)
            {
                size_t chunk = AUDIOD_SELFTEST_FRAMES - sent_b;
                if (chunk > SAVANXP_AUDIOD_MAX_FRAMES)
                {
                    chunk = SAVANXP_AUDIOD_MAX_FRAMES;
                }
                if (audiod_selftest_send_one(
                        sock_b, 1, &sequence_b, sent_b, chunk) < 0)
                {
                    failed = 1;
                }
                sent_b += chunk;
            }
            while ((got = audiod_recvfrom(
                        daemon_fd, datagram, sizeof(datagram), &source, 0)) > 0)
            {
                audiod_handle_datagram(daemon_fd, datagram, (size_t)got, &source, audiod_now_ms());
            }
        }
        if (failed)
        {
            audiod_print("AUDIOD SELFTEST FAIL could not send\n");
            goto fail;
        }
    }
    /* A broken datagram cannot bring anything down: it is counted and skipped. */
    address.ipv4 = SAVANXP_AUDIOD_HOST_IPV4;
    address.port = SAVANXP_AUDIOD_PORT;
    address.reserved = 0;
    memset(datagram, 0x5A, 32);
    if (audiod_sendto(sock_a, datagram, 32, &address) != 32)
    {
        audiod_print("AUDIOD SELFTEST FAIL sending the broken datagram failed\n");
        goto fail;
    }
    for (;;)
    {
        long got = audiod_recvfrom(
            daemon_fd, datagram, sizeof(datagram), &source, 100);
        uint64_t now_ms;
        if (got == -SAVANXP_ETIMEDOUT || got == -SAVANXP_EAGAIN)
        {
            break;
        }
        if (got < 0)
        {
            audiod_print("AUDIOD SELFTEST FAIL recv (%s)\n", audiod_error(got));
            goto fail;
        }
        now_ms = audiod_now_ms();
        audiod_handle_datagram(daemon_fd, datagram, (size_t)got, &source, now_ms);
    }
    {
        size_t index;
        int active = 0;
        for (index = 0; index < AUDIOD_MAX_STREAMS; ++index)
        {
            active += g_streams[index].used ? 1 : 0;
        }
        if (active != 2)
        {
            audiod_print("AUDIOD SELFTEST FAIL streams=%d, expected 2\n", active);
            goto fail;
        }
    }
    (void)audiod_render(mixed, AUDIOD_SELFTEST_FRAMES, audiod_now_ms());
    for (frame = 0; frame < AUDIOD_SELFTEST_FRAMES; ++frame)
    {
        int16_t expect =
            (int16_t)(audiod_selftest_tone(0, frame) + audiod_selftest_tone(1, frame));
        if (mixed[frame * 2u] != expect || mixed[frame * 2u + 1u] != expect)
        {
            ok = 0;
            break;
        }
    }
    if (!ok)
    {
        audiod_print("AUDIOD SELFTEST FAIL inexact mix at frame %u\n", (unsigned int)frame);
        goto fail;
    }
    /* Names, per-app volume and census: declare both, set A to 50 by its
     * port (learned from the census) and check the scaled mix. */
    {
        struct savanxp_audiod_declare declare_a;
        struct savanxp_audiod_declare declare_b;
        struct sxn_ipv4_endpoint control;
        struct audiod_census_entry census[8];
        long census_count;
        uint16_t port_a = 0;
        size_t i;
        size_t sent;

        memset(&declare_a, 0, sizeof(declare_a));
        declare_a.magic = SAVANXP_AUDIOD_CONTROL_MAGIC;
        declare_a.version = SAVANXP_AUDIOD_CONTROL_VERSION;
        declare_a.kind = SAVANXP_AUDIOD_DECLARE;
        memcpy(declare_a.name, "test-a", 7);
        memset(&declare_b, 0, sizeof(declare_b));
        declare_b.magic = SAVANXP_AUDIOD_CONTROL_MAGIC;
        declare_b.version = SAVANXP_AUDIOD_CONTROL_VERSION;
        declare_b.kind = SAVANXP_AUDIOD_DECLARE;
        memcpy(declare_b.name, "test-b", 7);
        control.ipv4 = SAVANXP_AUDIOD_HOST_IPV4;
        control.port = SAVANXP_AUDIOD_PORT;
        control.reserved = 0;
        if (audiod_sendto(sock_a, &declare_a, sizeof(declare_a), &control) !=
                (long)sizeof(declare_a) ||
            audiod_sendto(sock_b, &declare_b, sizeof(declare_b), &control) !=
                (long)sizeof(declare_b))
        {
            audiod_print("AUDIOD SELFTEST FAIL could not declare\n");
            goto fail;
        }
        /* Drain so the daemon handles the DECLAREs before the census: in
         * service the loop does it, here it has to be pumped by hand. */
        for (;;)
        {
            long got = audiod_recvfrom(
                daemon_fd, datagram, sizeof(datagram), &source, 0);
            if (got <= 0)
            {
                break;
            }
            audiod_handle_datagram(daemon_fd, datagram, (size_t)got, &source, audiod_now_ms());
        }
        /* The census by hand (not the POSIX sx_audio_server_list: nobody
         * would pump the daemon while it waits for the replies). */
        {
            struct savanxp_audiod_list_query query;
            long collected = 0;
            int rounds = 0;
            memset(&query, 0, sizeof(query));
            query.magic = SAVANXP_AUDIOD_CONTROL_MAGIC;
            query.version = SAVANXP_AUDIOD_CONTROL_VERSION;
            query.kind = SAVANXP_AUDIOD_LIST;
            if (audiod_sendto(sock_a, &query, sizeof(query), &control) !=
                (long)sizeof(query))
            {
                audiod_print("AUDIOD SELFTEST FAIL could not ask for the census\n");
                goto fail;
            }
            census_count = -1;
            while (rounds < 20 && collected < 2)
            {
                long got = audiod_recvfrom(
                    daemon_fd, datagram, sizeof(datagram), &source, 0);
                uint64_t now_ms = audiod_now_ms();
                long answer;
                if (got > 0)
                {
                    audiod_handle_datagram(
                        daemon_fd, datagram, (size_t)got, &source, now_ms);
                }
                answer = audiod_recvfrom(
                    sock_a, datagram, sizeof(datagram), &source, 20);
                if (answer == (long)sizeof(struct savanxp_audiod_list_reply))
                {
                    struct savanxp_audiod_list_reply reply;
                    memcpy(&reply, datagram, sizeof(reply));
                    if (reply.magic == SAVANXP_AUDIOD_CONTROL_MAGIC &&
                        reply.version == SAVANXP_AUDIOD_CONTROL_VERSION &&
                        reply.kind == SAVANXP_AUDIOD_REPLY && reply.count == 2 &&
                        reply.index < 2u)
                    {
                        census[reply.index].port = reply.port;
                        census[reply.index].volume = reply.volume;
                        memcpy(census[reply.index].name, reply.name,
                               sizeof(census[reply.index].name));
                        census[reply.index].name[sizeof(census[reply.index].name) - 1u] = '\0';
                        ++collected;
                    }
                }
                ++rounds;
            }
            if (collected == 2)
            {
                census_count = 2;
            }
        }
        if (census_count != 2)
        {
            audiod_print("AUDIOD SELFTEST FAIL census=%d\n", (int)census_count);
            goto fail;
        }
        for (i = 0; i < 2u; ++i)
        {
            if (strcmp(census[i].name, "test-a") == 0)
            {
                port_a = census[i].port;
            }
            if (census[i].volume != 100)
            {
                audiod_print("AUDIOD SELFTEST FAIL initial volume %u\n",
                        (unsigned int)census[i].volume);
                goto fail;
            }
        }
        if (port_a == 0)
        {
            audiod_print("AUDIOD SELFTEST FAIL test-a has no port\n");
            goto fail;
        }
        if (audiod_selftest_set_volume(sock_a, port_a, 50) < 0)
        {
            audiod_print("AUDIOD SELFTEST FAIL could not set the volume\n");
            goto fail;
        }
        for (sent = 0; sent < 480u;)
        {
            size_t chunk = 480u - sent;
            long got;
            if (chunk > SAVANXP_AUDIOD_MAX_FRAMES)
            {
                chunk = SAVANXP_AUDIOD_MAX_FRAMES;
            }
            if (audiod_selftest_send_one(sock_a, 0, &sequence_a, 4800u + sent, chunk) < 0 ||
                audiod_selftest_send_one(sock_b, 1, &sequence_b, 4800u + sent, chunk) < 0)
            {
                audiod_print("AUDIOD SELFTEST FAIL could not send again\n");
                goto fail;
            }
            sent += chunk;
            while ((got = audiod_recvfrom(
                        daemon_fd, datagram, sizeof(datagram), &source, 0)) > 0)
            {
                audiod_handle_datagram(daemon_fd, datagram, (size_t)got, &source, audiod_now_ms());
            }
        }
        (void)audiod_render(mixed, 480u, audiod_now_ms());
        ok = 1;
        for (frame = 0; frame < 480u; ++frame)
        {
            int16_t a = (int16_t)(audiod_selftest_tone(0, 4800u + frame) * 50 / 100);
            int16_t expect = (int16_t)(a + audiod_selftest_tone(1, 4800u + frame));
            if (mixed[frame * 2u] != expect || mixed[frame * 2u + 1u] != expect)
            {
                ok = 0;
                break;
            }
        }
        if (!ok)
        {
            audiod_print("AUDIOD SELFTEST FAIL inexact mix with volume at frame %u\n",
                    (unsigned int)frame);
            goto fail;
        }
    }
    if (sxn_write(audio_fd, mixed, sizeof(mixed)) != (long)sizeof(mixed))
    {
        audiod_print("AUDIOD SELFTEST FAIL could not write to the device\n");
        goto fail;
    }
    /* Hold it 2.5 s as audiostream does: a 100 ms burst never reaches the
     * WAV the host records (closing stops the engine before QEMU consumes
     * anything), and the continuous mix deserves to be heard too. Paced by
     * the wall clock so the device drains at real speed. */
    for (frame = 0; frame < 25u; ++frame)
    {
        if (sxn_write(audio_fd, mixed, sizeof(mixed)) != (long)sizeof(mixed))
        {
            audiod_print("AUDIOD SELFTEST FAIL could not hold the stream\n");
            goto fail;
        }
        audiod_sleep_ms(100);
    }
    /* Assert actual rendered samples, not only control metadata: muting A
     * leaves B intact; mute also covers PLC and restoring gain preserves it.
     * Reusing a port must reject the previous stream's delayed command. */
    {
        struct audiod_stream* a;
        struct audiod_stream* b;
        struct savanxp_audiod_stream_control control;
        int16_t rendered[2];
        int16_t frame_a[2] = {12000, -12000};
        int16_t frame_b[2] = {4000, -4000};
        uint32_t old_id;
        memset(g_streams,0,sizeof(g_streams));
        a = audiod_register_stream(50000,g_device_rate_hz,1000);
        b = audiod_register_stream(50001,g_device_rate_hz,1000);
        if (!a || !b) goto fail;
        memset(&control,0,sizeof(control));
        control.magic = SAVANXP_AUDIOD_CONTROL_MAGIC;
        control.version = SAVANXP_AUDIOD_CONTROL_VERSION;
        control.kind = SAVANXP_AUDIOD_STREAM_VOLUME;
        control.id = a->id; control.port = a->port; control.value = 50;
        audiod_handle_stream_control((const unsigned char*)&control,sizeof(control));
        (void)audiod_push_frames(a,frame_a,1); (void)audiod_push_frames(b,frame_b,1);
        (void)audiod_render(rendered,1,1000);
        if (rendered[0] != 10000 || rendered[1] != -10000 || a->peak_left != 6000 || b->peak_left != 4000) {
            audiod_print("AUDIOD SELFTEST FAIL stream gain/peak samples\n"); goto fail;
        }
        control.kind = SAVANXP_AUDIOD_STREAM_MUTED; control.value = 1;
        audiod_handle_stream_control((const unsigned char*)&control,sizeof(control));
        (void)audiod_push_frames(a,frame_a,1); (void)audiod_push_frames(b,frame_b,1);
        (void)audiod_render(rendered,1,1000);
        if (rendered[0] != 4000 || rendered[1] != -4000 || a->peak_left != 0) {
            audiod_print("AUDIOD SELFTEST FAIL per-stream mute affects another client\n"); goto fail;
        }
        a->last_audio_ms = b->last_audio_ms = 1000;
        (void)audiod_render(rendered,1,1010);
        if (rendered[0] != 4000 || rendered[1] != -4000) {
            audiod_print("AUDIOD SELFTEST FAIL mute ignored by PLC\n"); goto fail;
        }
        control.value = 0;
        audiod_handle_stream_control((const unsigned char*)&control,sizeof(control));
        (void)audiod_render(rendered,1,1020);
        if (rendered[0] != 10000 || a->volume != 50 || a->muted) {
            audiod_print("AUDIOD SELFTEST FAIL unmute did not preserve gain\n"); goto fail;
        }
        old_id = a->id;
        memset(a,0,sizeof(*a));
        a = audiod_register_stream(50000,g_device_rate_hz,1100);
        control.id = old_id; control.value = 1;
        audiod_handle_stream_control((const unsigned char*)&control,sizeof(control));
        if (!a || a->muted || a->id == old_id) {
            audiod_print("AUDIOD SELFTEST FAIL stale stream control accepted\n"); goto fail;
        }
    }
    audiod_print("AUDIOD SELFTEST PASS\n");
    sxn_close((long)sock_a);
    sxn_close((long)sock_b);
    sxn_close((long)daemon_fd);
    sxn_close((long)audio_fd);
    return 0;

fail:
    if (sock_a >= 0)
    {
        sxn_close((long)sock_a);
    }
    if (sock_b >= 0)
    {
        sxn_close((long)sock_b);
    }
    if (daemon_fd >= 0)
    {
        sxn_close((long)daemon_fd);
    }
    sxn_close((long)audio_fd);
    return 1;
}

int main(int argc, char** argv)
{
    struct savanxp_audio_info info = {0};
    long audio_fd;
    long sock_fd;

    if (argc == 2 && strcmp(argv[1],"--save-preferences") == 0) return audiod_preference_save_child();
    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0)
    {
        return audiod_selftest();
    }
    g_preferences_enabled = !(argc == 2 && strcmp(argv[1],"--no-preferences") == 0);
    if (argc == 2 && strcmp(argv[1], SAVANXP_SERVICE_ARGUMENT) == 0)
    {
        /* Started by init, with its control channel. */
        g_service_control = SAVANXP_SERVICE_CONTROL_HANDLE;
        (void)sxn_set_nonblocking(g_service_control, 1);
    }
    else if (argc > 2 || (argc == 2 && g_preferences_enabled))
    {
        audiod_print("usage: audiod [--selftest | --no-preferences | " SAVANXP_SERVICE_ARGUMENT "]\n");
        return 1;
    }

    /* Reserve the native name first, before waiting for the PCM writer. */
    g_native_port = sxn_port_create(SAVANXP_AUDIOD_PORT_NAME);
    if (g_native_port == -SAVANXP_EEXIST) {
        audiod_print("audiod: service already running\n");
        return 0;
    }
    if (g_native_port < 0) {
        audiod_print("audiod: cannot create native port (%s)\n", audiod_error(g_native_port));
        return 1;
    }
    sock_fd = audiod_open_socket();
    if (sock_fd < 0 || audiod_check_loopback(sock_fd) < 0) {
        if (sock_fd >= 0) sxn_close((long)sock_fd);
        sock_fd = -1;
        audiod_print("audiod: UDP unavailable; serving native clients\n");
    }

    audio_fd = (long)audiod_audio_open();
    if (audio_fd < 0)
    {
        audiod_print("audiod: /dev/audio0 unavailable (%s)\n", audiod_error(audio_fd));
        sxn_close((long)sock_fd);
        return 1;
    }
    if (audiod_audio_get_info(audio_fd, &info) < 0 || info.sample_rate_hz == 0 ||
        info.channels != 2 || info.bits_per_sample != 16 || info.frame_bytes != 4)
    {
        audiod_print("audiod: unexpected audio format\n");
        sxn_close((long)sock_fd);
        sxn_close((long)audio_fd);
        return 1;
    }
    g_device_rate_hz = info.sample_rate_hz;
    if (audiod_acquire_device(audio_fd, &info) < 0)
    {
        audiod_print("audiod: cannot write /dev/audio0\n");
        sxn_close((long)sock_fd);
        sxn_close((long)audio_fd);
        return 1;
    }
    g_audio_fd = audio_fd;
    audiod_preferences_load();
    if (g_preferences_enabled) g_preferences_error = audiod_preferences_start_worker();
    audiod_print("audiod: mixing at %u Hz\n", g_device_rate_hz);
    return audiod_serve(sock_fd, audio_fd);
}
