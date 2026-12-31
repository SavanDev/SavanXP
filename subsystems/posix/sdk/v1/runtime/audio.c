#include "savanxp/audio.h"

#include "savanxp/audio_server.h"
#include "savanxp/libc.h"
#include "sxn/sxn.h"
#include "sxn/sxnaudio.h"

#include <stdlib.h>
#include <string.h>

static int sx_audio_voice_index_valid(
    const struct sx_audio_mixer* mixer,
    size_t voice_index)
{
    return mixer != 0 && mixer->initialized && mixer->voices != 0 &&
        voice_index < mixer->voice_count;
}

static void sx_audio_voice_set_pan(
    struct sx_audio_voice* voice,
    int volume,
    int separation)
{
    if (voice == 0)
    {
        return;
    }
    if (volume < 0)
    {
        volume = 0;
    }
    else if (volume > 127)
    {
        volume = 127;
    }
    if (separation < 0)
    {
        separation = 0;
    }
    else if (separation > 254)
    {
        separation = 254;
    }
    voice->left_gain = (volume * (254 - separation)) / 254;
    voice->right_gain = (volume * separation) / 254;
}

void sx_audio_mixer_disable(struct sx_audio_mixer* mixer)
{
    size_t index;

    if (mixer == 0)
    {
        return;
    }
    if (mixer->initialized && mixer->fd >= 0)
    {
        (void)savanxp_close(mixer->fd);
    }
    mixer->fd = -1;
    mixer->initialized = 0;
    sx_audio_server_link_close(&mixer->server_link);
    memset(&mixer->info, 0, sizeof(mixer->info));
    mixer->frame_remainder = 0;
    mixer->last_update_ms = 0;
    mixer->clock_valid = 0;
    if (mixer->voices != 0)
    {
        for (index = 0; index < mixer->voice_count; ++index)
        {
            mixer->voices[index].active = 0;
        }
    }
}

int sx_audio_mixer_init(
    struct sx_audio_mixer* mixer,
    size_t voice_count,
    uint32_t max_delta_ms)
{
    struct savanxp_audio_info info = {0};
    int fd;

    if (mixer == 0)
    {
        return -SAVANXP_EINVAL;
    }
    if (mixer->initialized || mixer->voices != 0 || mixer->mix_buffer != 0)
    {
        sx_audio_mixer_destroy(mixer);
    }
    memset(mixer, 0, sizeof(*mixer));
    mixer->fd = -1;
    mixer->server_link.udp_fd = -1;
    if (voice_count == 0 || voice_count > SX_AUDIO_MIXER_MAX_VOICES)
    {
        return -SAVANXP_EINVAL;
    }
    mixer->max_delta_ms = max_delta_ms != 0 ? max_delta_ms : SX_AUDIO_DEFAULT_MAX_DELTA_MS;
    if (mixer->max_delta_ms > SX_AUDIO_MAX_CATCHUP_MS)
    {
        mixer->max_delta_ms = SX_AUDIO_MAX_CATCHUP_MS;
    }

    fd = (int)audio_open();
    if (fd < 0)
    {
        return fd;
    }
    if (audio_get_info(fd, &info) < 0 ||
        info.sample_rate_hz == 0 ||
        info.channels != 2 ||
        info.bits_per_sample != 16 ||
        info.frame_bytes != 4)
    {
        (void)savanxp_close(fd);
        return -SAVANXP_EINVAL;
    }

    mixer->voices = (struct sx_audio_voice*)calloc(voice_count, sizeof(*mixer->voices));
    if (mixer->voices == 0)
    {
        (void)savanxp_close(fd);
        mixer->voice_count = 0;
        return -SAVANXP_ENOMEM;
    }
    mixer->fd = fd;
    mixer->info = info;
    mixer->voice_count = voice_count;
    mixer->initialized = 1;
    mixer->last_update_ms = (uint32_t)uptime_ms();
    mixer->clock_valid = 1;
    return 0;
}

void sx_audio_mixer_destroy(struct sx_audio_mixer* mixer)
{
    if (mixer == 0)
    {
        return;
    }
    sx_audio_mixer_disable(mixer);
    if (mixer->mix_buffer != 0)
    {
        free(mixer->mix_buffer);
    }
    if (mixer->voices != 0)
    {
        free(mixer->voices);
    }
    memset(mixer, 0, sizeof(*mixer));
    mixer->fd = -1;
    mixer->server_link.udp_fd = -1;
}

int sx_audio_mixer_active(const struct sx_audio_mixer* mixer)
{
    return mixer != 0 && mixer->initialized && mixer->fd >= 0;
}

int sx_audio_mixer_set_pan(
    struct sx_audio_mixer* mixer,
    size_t voice_index,
    int volume,
    int separation)
{
    if (!sx_audio_voice_index_valid(mixer, voice_index))
    {
        return -SAVANXP_EINVAL;
    }
    sx_audio_voice_set_pan(&mixer->voices[voice_index], volume, separation);
    return 0;
}

int sx_audio_mixer_start_voice(
    struct sx_audio_mixer* mixer,
    size_t voice_index,
    const unsigned char* samples,
    uint32_t sample_count,
    uint32_t sample_rate_hz,
    uint32_t pitch_q16,
    int volume,
    int separation)
{
    struct sx_audio_voice* voice;
    uint64_t numerator;
    uint64_t step;

    if (!sx_audio_voice_index_valid(mixer, voice_index) || mixer->fd < 0 ||
        samples == 0 || sample_count == 0 || sample_rate_hz == 0 || pitch_q16 == 0)
    {
        return -SAVANXP_EINVAL;
    }

    numerator = (uint64_t)sample_rate_hz * (uint64_t)pitch_q16;
    step = numerator / mixer->info.sample_rate_hz;
    if (step == 0)
    {
        step = 1;
    }

    voice = &mixer->voices[voice_index];
    voice->samples = samples;
    voice->sample_count = sample_count;
    voice->sample_rate_hz = sample_rate_hz;
    voice->position_fixed = 0;
    voice->step_fixed = step;
    voice->loop = 0;
    sx_audio_voice_set_pan(voice, volume, separation);
    voice->active = 1;
    return 0;
}

int sx_audio_mixer_stop_voice(struct sx_audio_mixer* mixer, size_t voice_index)
{
    if (!sx_audio_voice_index_valid(mixer, voice_index))
    {
        return -SAVANXP_EINVAL;
    }
    memset(&mixer->voices[voice_index], 0, sizeof(mixer->voices[voice_index]));
    return 0;
}

int sx_audio_mixer_voice_playing(const struct sx_audio_mixer* mixer, size_t voice_index)
{
    return sx_audio_voice_index_valid(mixer, voice_index) &&
        mixer->voices[voice_index].active;
}

int sx_audio_mixer_set_voice_loop(
    struct sx_audio_mixer* mixer,
    size_t voice_index,
    int loop)
{
    if (!sx_audio_voice_index_valid(mixer, voice_index))
    {
        return -SAVANXP_EINVAL;
    }
    mixer->voices[voice_index].loop = loop != 0;
    return 0;
}

void sx_audio_mixer_set_client_name(
    struct sx_audio_mixer* mixer,
    const char* name)
{
    if (mixer == 0)
    {
        return;
    }
    sx_audio_server_set_client_name(&mixer->server_link, name);
}

static int sx_audio_mixer_ensure_capacity(struct sx_audio_mixer* mixer, size_t frames)
{
    int16_t* buffer;
    size_t bytes;

    if (frames <= mixer->mix_buffer_frames)
    {
        return 1;
    }
    if (frames > SIZE_MAX / mixer->info.channels / sizeof(int16_t))
    {
        return 0;
    }
    bytes = frames * mixer->info.channels * sizeof(int16_t);
    buffer = (int16_t*)realloc(mixer->mix_buffer, bytes);
    if (buffer == 0)
    {
        return 0;
    }
    mixer->mix_buffer = buffer;
    mixer->mix_buffer_frames = frames;
    return 1;
}

static size_t sx_audio_mixer_frames_due(struct sx_audio_mixer* mixer)
{
    uint32_t now = (uint32_t)uptime_ms();
    uint32_t delta_ms;
    uint64_t numerator;

    if (!mixer->clock_valid)
    {
        mixer->last_update_ms = now;
        mixer->clock_valid = 1;
        return 0;
    }
    delta_ms = now - mixer->last_update_ms;
    mixer->last_update_ms = now;
    if (delta_ms == 0)
    {
        return 0;
    }
    if (delta_ms > mixer->max_delta_ms)
    {
        delta_ms = mixer->max_delta_ms;
    }

    numerator = (uint64_t)delta_ms * (uint64_t)mixer->info.sample_rate_hz +
        (uint64_t)mixer->frame_remainder;
    mixer->frame_remainder = (uint32_t)(numerator % 1000u);
    return (size_t)(numerator / 1000u);
}

static int16_t sx_audio_soft_clip(int mixed)
{
    /* Rodilla suave a 0.75 del fondo de escala, 8:1 por encima. Las SFX de
     * los juegos son cuadradas a fondo de escala por naturaleza (crest ~1),
     * y con 8 voces a 127 tres solapadas ya cuadran un clamp duro -- que es
     * lo que se escuchaba saturado por mas que se bajara el volumen maestro
     * (la forma cuadrada ya venia rota de la mezcla). Por debajo de la
     * rodilla no se toca ni un bit, asi que una mezcla que no clipeaba es
     * identica; por encima se comprime en vez de cuadrar, y solo un extremo
     * absurdo llega al clamp final. */
    const int knee = 24576;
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
    return (int16_t)mixed;
}

static void sx_audio_mixer_render(
    struct sx_audio_mixer* mixer,
    size_t frames)
{
    size_t frame;

    memset(mixer->mix_buffer, 0, frames * mixer->info.channels * sizeof(int16_t));
    for (frame = 0; frame < frames; ++frame)
    {
        int mixed_left = 0;
        int mixed_right = 0;
        size_t voice_index;

        for (voice_index = 0; voice_index < mixer->voice_count; ++voice_index)
        {
            struct sx_audio_voice* voice = &mixer->voices[voice_index];
            uint64_t sample_index_wide;
            uint32_t sample_index;
            int sample_value;

            if (!voice->active || voice->samples == 0)
            {
                continue;
            }
            sample_index_wide = voice->position_fixed >> 16;
            if (sample_index_wide >= (uint64_t)voice->sample_count)
            {
                if (voice->loop && voice->sample_count != 0)
                {
                    voice->position_fixed %= (uint64_t)voice->sample_count << 16;
                    sample_index_wide = voice->position_fixed >> 16;
                }
                else
                {
                    voice->active = 0;
                    continue;
                }
            }
            sample_index = (uint32_t)sample_index_wide;

            sample_value = ((int)voice->samples[sample_index] - 128) * 256;
            mixed_left += (sample_value * voice->left_gain) / 127;
            mixed_right += (sample_value * voice->right_gain) / 127;
            if (voice->position_fixed > UINT64_MAX - voice->step_fixed)
            {
                voice->active = 0;
                continue;
            }
            voice->position_fixed += voice->step_fixed;
            if ((voice->position_fixed >> 16) >= (uint64_t)voice->sample_count)
            {
                if (voice->loop && voice->sample_count != 0)
                {
                    voice->position_fixed %= (uint64_t)voice->sample_count << 16;
                }
                else
                {
                    voice->active = 0;
                }
            }
        }

        mixer->mix_buffer[(frame * mixer->info.channels) + 0] =
            sx_audio_soft_clip(mixed_left);
        mixer->mix_buffer[(frame * mixer->info.channels) + 1] =
            sx_audio_soft_clip(mixed_right);
    }
}

// The object floor is shared with SUN; POSIX lifecycle/filesystem calls stay
// in their own subsystem. Weak boundaries let host tests supply pipe endpoints.
__attribute__((weak)) long sx_audio_native_connect(void)
{
    int32_t handles[2] = {-1,-1};
    long result = sxn_port_connect(SAVANXP_AUDIOD_PORT_NAME,handles);
    if (result < 0) return result;
    (void)sxn_close(handles[1]); // Playback does not receive unsolicited replies.
    result = sxn_set_nonblocking(handles[0],1);
    if (result < 0) { (void)sxn_close(handles[0]); return result; }
    return handles[0];
}
__attribute__((weak)) long sx_audio_native_write(int handle, const void* data, size_t bytes)
{
    return sxn_write(handle,data,bytes);
}
__attribute__((weak)) void sx_audio_native_close(int handle) { (void)sxn_close(handle); }

void sx_audio_server_link_init(struct sx_audio_server_link* link)
{
    if (link == 0)
    {
        return;
    }
    link->mode = 0;
    link->udp_fd = -1;
    link->sequence = 0;
    memset(link->client_name, 0, sizeof(link->client_name));
    link->last_declare_ms = 0;
}

void sx_audio_server_link_close(struct sx_audio_server_link* link)
{
    if (link == 0)
    {
        return;
    }
    if (link->udp_fd >= 0)
    {
        if (link->mode == 3) sx_audio_native_close(link->udp_fd);
        else (void)savanxp_close(link->udp_fd);
    }
    // The configured role belongs to the program and survives reconnection.
    link->mode = 0;
    link->udp_fd = -1;
    link->sequence = 0;
    link->last_declare_ms = 0;
}

void sx_audio_server_set_client_name(
    struct sx_audio_server_link* link,
    const char* name)
{
    size_t index = 0;

    if (link == 0)
    {
        return;
    }
    memset(link->client_name, 0, sizeof(link->client_name));
    link->last_declare_ms = 0;
    if (name == 0)
    {
        return;
    }
    while (index + 1u < sizeof(link->client_name) && name[index] != '\0')
    {
        link->client_name[index] = name[index];
        ++index;
    }
}

static void sx_audio_server_address(struct savanxp_sockaddr_in* address)
{
    address->ipv4 = SAVANXP_AUDIOD_HOST_IPV4;
    address->port = SAVANXP_AUDIOD_PORT;
    address->reserved0 = 0;
}

static long sx_audio_server_declare(int socket_fd, const char* name)
{
    struct savanxp_audiod_declare declare;
    struct savanxp_sockaddr_in address;

    if (socket_fd < 0 || name == 0 || name[0] == '\0')
    {
        return -SAVANXP_EINVAL;
    }
    memset(&declare, 0, sizeof(declare));
    declare.magic = SAVANXP_AUDIOD_CONTROL_MAGIC;
    declare.version = SAVANXP_AUDIOD_CONTROL_VERSION;
    declare.kind = SAVANXP_AUDIOD_DECLARE;
    {
        size_t index = 0;
        while (index + 1u < sizeof(declare.name) && name[index] != '\0')
        {
            declare.name[index] = name[index];
            ++index;
        }
    }
    sx_audio_server_address(&address);
    if (savanxp_sendto(socket_fd, &declare, sizeof(declare), &address) != (long)sizeof(declare))
    {
        return -SAVANXP_EIO;
    }
    return 0;
}

long sx_audio_server_set_volume(
    int socket_fd,
    uint16_t target_port,
    int volume)
{
    struct savanxp_audiod_set_volume request;
    struct savanxp_sockaddr_in address;

    if (socket_fd < 0 || target_port == 0 || volume < 0 || volume > 100)
    {
        return -SAVANXP_EINVAL;
    }
    memset(&request, 0, sizeof(request));
    request.magic = SAVANXP_AUDIOD_CONTROL_MAGIC;
    request.version = SAVANXP_AUDIOD_CONTROL_VERSION;
    request.kind = SAVANXP_AUDIOD_SET_VOLUME;
    request.target_port = target_port;
    request.volume = (uint8_t)volume;
    sx_audio_server_address(&address);
    if (savanxp_sendto(socket_fd, &request, sizeof(request), &address) != (long)sizeof(request))
    {
        return -SAVANXP_EIO;
    }
    return 0;
}

long sx_audio_server_list(
    int socket_fd,
    struct sx_audio_server_entry* out,
    size_t capacity)
{
    struct savanxp_audiod_list_query query;
    struct savanxp_sockaddr_in address;
    struct savanxp_sockaddr_in source;
    unsigned char datagram[128];
    long total = -1;
    long collected = 0;

    if (socket_fd < 0 || (out == 0 && capacity != 0))
    {
        return -SAVANXP_EINVAL;
    }
    memset(&query, 0, sizeof(query));
    query.magic = SAVANXP_AUDIOD_CONTROL_MAGIC;
    query.version = SAVANXP_AUDIOD_CONTROL_VERSION;
    query.kind = SAVANXP_AUDIOD_LIST;
    sx_audio_server_address(&address);
    if (out != 0 && capacity != 0)
    {
        /* Llenar de ceros lo que no llegue: una respuesta perdida no puede
         * dejar basura legible en una entrada. */
        memset(out, 0, capacity * sizeof(*out));
    }
    if (savanxp_sendto(socket_fd, &query, sizeof(query), &address) != (long)sizeof(query))
    {
        return -SAVANXP_EIO;
    }
    for (;;)
    {
        long got = savanxp_recvfrom(
            socket_fd, datagram, sizeof(datagram), &source, 200);
        struct savanxp_audiod_list_reply reply;

        if (got == -SAVANXP_ETIMEDOUT || got == -SAVANXP_EAGAIN)
        {
            break;
        }
        if (got != (long)sizeof(reply))
        {
            continue;
        }
        memcpy(&reply, datagram, sizeof(reply));
        if (reply.magic != SAVANXP_AUDIOD_CONTROL_MAGIC ||
            reply.version != SAVANXP_AUDIOD_CONTROL_VERSION ||
            reply.kind != SAVANXP_AUDIOD_REPLY)
        {
            continue;
        }
        if (total < 0)
        {
            total = reply.count;
        }
        else if (reply.count != (uint8_t)total)
        {
            continue;
        }
        if (reply.index < (uint8_t)total && (size_t)reply.index < capacity && out != 0)
        {
            out[reply.index].port = reply.port;
            out[reply.index].volume = reply.volume;
            memcpy(out[reply.index].name, reply.name, sizeof(out[reply.index].name));
            out[reply.index].name[sizeof(out[reply.index].name) - 1u] = '\0';
            ++collected;
        }
        if (total >= 0 && collected >= total)
        {
            break;
        }
    }
    /* Sin ninguna respuesta valida no hay censo: el demonio no contesto
     * (caido a mitad de camino) en vez de un censo vacio, que vuelve con
     * su propia respuesta de count 0. */
    if (total < 0)
    {
        return -SAVANXP_ETIMEDOUT;
    }
    return total;
}

long sx_audio_server_send(
    int socket_fd,
    uint32_t* sequence,
    const int16_t* frames,
    size_t frame_count,
    uint32_t rate_hz)
{
    struct savanxp_sockaddr_in address;
    size_t offset = 0;

    if (socket_fd < 0 || sequence == 0 || (frames == 0 && frame_count != 0) || rate_hz == 0)
    {
        return -SAVANXP_EINVAL;
    }
    address.ipv4 = SAVANXP_AUDIOD_HOST_IPV4;
    address.port = SAVANXP_AUDIOD_PORT;
    address.reserved0 = 0;

    while (offset < frame_count)
    {
        unsigned char datagram[SAVANXP_AUDIOD_MAX_DATAGRAM];
        struct savanxp_audiod_header* header = (struct savanxp_audiod_header*)datagram;
        size_t chunk = frame_count - offset;
        size_t bytes;
        long sent;

        if (chunk > SAVANXP_AUDIOD_MAX_FRAMES)
        {
            chunk = SAVANXP_AUDIOD_MAX_FRAMES;
        }
        bytes = sizeof(*header) + chunk * 4u;
        header->magic = SAVANXP_AUDIOD_MAGIC;
        header->version = SAVANXP_AUDIOD_VERSION;
        header->channels = 2;
        header->sample_rate_hz = rate_hz;
        header->sequence = (*sequence)++;
        memcpy(datagram + sizeof(*header), frames + offset * 2u, chunk * 4u);
        sent = savanxp_sendto(socket_fd, datagram, bytes, &address);
        if (sent != (long)bytes)
        {
            return sent < 0 ? sent : -SAVANXP_EIO;
        }
        offset += chunk;
    }
    return 0;
}

/* Re-anuncia el nombre cada tanto: la entrada expira con el silencio, un
 * demonio nuevo no conoce las viejas, y un DECLARE se puede perder como
 * cualquier datagrama. Barato (40 bytes cada 10 s) y sin estado que fallar. */
#define SX_AUDIO_SERVER_DECLARE_PERIOD_MS 10000u

static void sx_audio_server_heartbeat(struct sx_audio_server_link* link)
{
    uint64_t now_ms;

    if (link->client_name[0] == '\0' || link->udp_fd < 0)
    {
        return;
    }
    now_ms = (uint64_t)uptime_ms();
    if (link->last_declare_ms != 0 &&
        now_ms - link->last_declare_ms < (uint64_t)SX_AUDIO_SERVER_DECLARE_PERIOD_MS)
    {
        return;
    }
    if (sx_audio_server_declare(link->udp_fd, link->client_name) == 0)
    {
        link->last_declare_ms = now_ms;
    }
}

static long sx_audio_server_native_record(struct sx_audio_server_link* link, const void* data, size_t length)
{
    struct savanxp_audiod_record record = {0};
    long written;
    record.magic = SAVANXP_AUDIOD_RECORD_MAGIC; record.length = (uint32_t)length;
    memcpy(record.payload,data,length);
    written = sx_audio_native_write(link->udp_fd,&record,sizeof(record));
    return written == sizeof(record) ? 0 : written < 0 ? written : -SAVANXP_EIO;
}
static long sx_audio_server_native_output(struct sx_audio_server_link* link,
    const int16_t* frames, size_t bytes, uint32_t rate_hz)
{
    size_t offset = 0;
    if (!link->last_declare_ms)
    {
        struct savanxp_audiod_declare declare = {SAVANXP_AUDIOD_CONTROL_MAGIC,
            SAVANXP_AUDIOD_CONTROL_VERSION,SAVANXP_AUDIOD_DECLARE,{0}};
        long result;
        memcpy(declare.name,link->client_name,sizeof(declare.name));
        result = sx_audio_server_native_record(link,&declare,sizeof(declare));
        if (result < 0) return result == -SAVANXP_EAGAIN ? 0 : result;
        link->last_declare_ms = uptime_ms()+1;
    }
    while (offset < bytes)
    {
        unsigned char data[SAVANXP_AUDIOD_RECORD_PAYLOAD];
        struct savanxp_audiod_header header = {SAVANXP_AUDIOD_MAGIC,SAVANXP_AUDIOD_VERSION,2,
            rate_hz,link->sequence};
        size_t chunk = bytes-offset;
        long result;
        if (chunk > SAVANXP_AUDIOD_RECORD_MAX_FRAMES*4u) chunk = SAVANXP_AUDIOD_RECORD_MAX_FRAMES*4u;
        memcpy(data,&header,sizeof(header)); memcpy(data+sizeof(header),(const unsigned char*)frames+offset,chunk);
        result = sx_audio_server_native_record(link,data,sizeof(header)+chunk);
        if (result < 0) return result == -SAVANXP_EAGAIN ? 0 : result;
        ++link->sequence; offset += chunk;
    }
    return 1;
}

long sx_audio_server_output(
    struct sx_audio_server_link* link,
    int audio_fd,
    const int16_t* frames,
    size_t bytes,
    uint32_t rate_hz)
{
    long written;

    if (link == 0 || frames == 0 || bytes == 0 || (bytes % 4u) != 0 || rate_hz == 0)
    {
        return -SAVANXP_EINVAL;
    }
    if (link->mode == 3)
    {
        written = sx_audio_server_native_output(link,frames,bytes,rate_hz);
        if (written >= 0) return written;
        sx_audio_server_link_close(link);
    }
    if (link->mode == 2)
    {
        if (sx_audio_server_send(
                link->udp_fd, &link->sequence, frames, bytes / 4u, rate_hz) == 0)
        {
            sx_audio_server_heartbeat(link);
            return 1;
        }
        // The UDP socket can reach a replacement daemon at the same address.
        link->mode = 0;
    }
    // A successful device write selects direct output; EBUSY tries the service.
    written = savanxp_write(audio_fd, frames, bytes);
    if (written == (long)bytes)
    {
        link->mode = 1;
        return 1;
    }
    if (written != -(long)SAVANXP_EBUSY)
    {
        return written < 0 ? written : -SAVANXP_EIO;
    }
    written = sx_audio_native_connect();
    if (written >= 0)
    {
        if (link->udp_fd >= 0) (void)savanxp_close(link->udp_fd);
        link->udp_fd = (int)written; link->mode = 3; link->sequence = 0; link->last_declare_ms = 0;
        written = sx_audio_server_native_output(link,frames,bytes,rate_hz);
        if (written >= 0) return written;
        sx_audio_server_link_close(link);
        return 0;
    }
    if (link->udp_fd < 0)
    {
        long sock = savanxp_socket(
            SAVANXP_AF_INET, SAVANXP_SOCK_DGRAM, SAVANXP_IPPROTO_UDP);
        if (sock < 0)
        {
            return sock;
        }
        link->udp_fd = (int)sock;
    }
    if (link->client_name[0] != '\0')
    {
        /* Episodio remoto nuevo (o reanudado): presentar el stream antes
         * del primer slice para que nazca con nombre. */
        (void)sx_audio_server_declare(link->udp_fd, link->client_name);
        link->last_declare_ms = uptime_ms();
    }
    if (sx_audio_server_send(
            link->udp_fd, &link->sequence, frames, bytes / 4u, rate_hz) == 0)
    {
        link->mode = 2;
        return 1;
    }
    return 0;
}

long sx_audio_mixer_update(struct sx_audio_mixer* mixer)
{
    size_t frames;
    size_t bytes;

    if (mixer == 0 || !mixer->initialized || mixer->fd < 0 || mixer->voices == 0)
    {
        return 0;
    }
    frames = sx_audio_mixer_frames_due(mixer);
    if (frames == 0)
    {
        return 0;
    }
    if (!sx_audio_mixer_ensure_capacity(mixer, frames))
    {
        sx_audio_mixer_disable(mixer);
        return -SAVANXP_ENOMEM;
    }

    sx_audio_mixer_render(mixer, frames);
    if (frames > SIZE_MAX / mixer->info.frame_bytes)
    {
        sx_audio_mixer_disable(mixer);
        return -SAVANXP_EINVAL;
    }
    bytes = frames * (size_t)mixer->info.frame_bytes;
    {
        /* Por el demonio si esta, o directo al device si no: el enlace
         * aprende solo con el primer write (EBUSY = remoto). */
        long sent = sx_audio_server_output(
            &mixer->server_link,
            mixer->fd,
            mixer->mix_buffer,
            bytes,
            mixer->info.sample_rate_hz);
        if (sent < 0)
        {
            sx_audio_mixer_disable(mixer);
            return sent;
        }
        return sent;
    }
}

long sx_audio_server_snapshot(struct savanxp_audiod_snapshot* out)
{
    struct sxnaudio_control control;
    long result;
    long pause;
    int attempt;

    if (out == 0)
    {
        return -SAVANXP_EINVAL;
    }
    result = sxnaudio_control_open(&control);
    if (result < 0)
    {
        return result;
    }
    /* Waited on with a timeout, never set: the object floor's sleep. */
    pause = sxn_event_create(SXN_EVENT_MANUAL_RESET);
    result = pause < 0 ? pause : sxnaudio_control_query(&control, 1u);
    /* The daemon answers within a turn of its mixer; a second is plenty. */
    for (attempt = 0; result >= 0 && attempt < 100; ++attempt)
    {
        long got = sxnaudio_control_read(&control, out);
        if (got == 1)
        {
            result = 1;
            break;
        }
        if (got < 0)
        {
            result = got;
            break;
        }
        (void)sxn_wait_one(pause, 10);
    }
    if (pause >= 0)
    {
        (void)sxn_close(pause);
    }
    sxnaudio_control_close(&control);
    return result == 1 ? 0 : result < 0 ? result : -SAVANXP_ETIMEDOUT;
}

long sx_audio_server_stream_control(
    const struct savanxp_audiod_stream_state* stream,
    uint16_t kind,
    uint8_t value)
{
    struct sxnaudio_control control;
    long result;

    if (stream == 0)
    {
        return -SAVANXP_EINVAL;
    }
    result = sxnaudio_control_open(&control);
    if (result < 0)
    {
        return result;
    }
    result = sxnaudio_control_change(&control, stream, kind, value);
    sxnaudio_control_close(&control);
    return result < 0 ? result : 0;
}
