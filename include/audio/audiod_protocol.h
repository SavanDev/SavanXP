#pragma once

/* audiod's wire protocol (docs/media/AUDIO_DAEMON.md): what a client sends to
 * the mixing daemon, whichever subsystem it belongs to.
 *
 * It belongs to neither subsystem, like wm/wm_protocol.h. SUN and rebuilt
 * POSIX clients use the native port SAVANXP_AUDIOD_PORT_NAME; legacy POSIX
 * clients retain UDP loopback (savanxp/audio_server.h). Both carry the same
 * datagrams; the port only wraps each one in a fixed-size record.
 */

#include <stdint.h>

/* The UDP endpoint of the compatibility transport. The kernel short-circuits
 * its configured IPv4 address; it does not implement 127.0.0.1. Native
 * playback does not depend on this network configuration. */
#define SAVANXP_AUDIOD_PORT 47830u
#define SAVANXP_AUDIOD_HOST_IPV4 ((10u << 24) | (0u << 16) | (2u << 8) | 15u)

/* A datagram: this header, in host order (it never leaves the machine),
 * followed by s16le stereo samples at the declared rate, at most
 * SAVANXP_AUDIOD_MAX_FRAMES of them. The kernel refuses UDP payloads above
 * 1024 bytes, so the limit is not negotiable. */
#define SAVANXP_AUDIOD_MAGIC 0x53415544u /* "SAUD" */
#define SAVANXP_AUDIOD_VERSION 1u
#define SAVANXP_AUDIOD_MAX_DATAGRAM 1024u
#define SAVANXP_AUDIOD_HEADER_BYTES 16u
#define SAVANXP_AUDIOD_MAX_FRAMES \
    ((SAVANXP_AUDIOD_MAX_DATAGRAM - SAVANXP_AUDIOD_HEADER_BYTES) / 4u)

struct savanxp_audiod_header {
    uint32_t magic; /* SAVANXP_AUDIOD_MAGIC */
    uint16_t version; /* SAVANXP_AUDIOD_VERSION */
    uint16_t channels; /* 2, the only layout the daemon mixes */
    uint32_t sample_rate_hz; /* must be the device's */
    uint32_t sequence; /* one step per datagram, to count losses */
};

/* Control: another magic on the same channel. No handshake here either: each
 * message is identified by its sender (audio and DECLARE) or by the stream it
 * names (SET_VOLUME). Versioned like the audio. */
#define SAVANXP_AUDIOD_CONTROL_MAGIC 0x53415543u /* "SAUC" */
#define SAVANXP_AUDIOD_CONTROL_VERSION 1u
#define SAVANXP_AUDIOD_NAME_BYTES 32u /* with the NUL; longer names are cut */

enum savanxp_audiod_control_kind {
    SAVANXP_AUDIOD_DECLARE = 1, /* "this is me": names the sender's stream */
    SAVANXP_AUDIOD_SET_VOLUME = 2, /* sets another stream's volume */
    SAVANXP_AUDIOD_LIST = 3, /* asks for the census; answered with REPLYs */
    SAVANXP_AUDIOD_REPLY = 4, /* one stream of the census */
};

struct savanxp_audiod_declare {
    uint32_t magic; /* CONTROL_MAGIC */
    uint16_t version; /* CONTROL_VERSION */
    uint16_t kind; /* DECLARE */
    char name[SAVANXP_AUDIOD_NAME_BYTES];
};

struct savanxp_audiod_set_volume {
    uint32_t magic;
    uint16_t version;
    uint16_t kind; /* SET_VOLUME */
    uint16_t target_port;
    uint8_t volume; /* 0..100 */
    uint8_t reserved;
};

struct savanxp_audiod_list_query {
    uint32_t magic;
    uint16_t version;
    uint16_t kind; /* LIST */
};

struct savanxp_audiod_list_reply {
    uint32_t magic;
    uint16_t version;
    uint16_t kind; /* REPLY */
    uint8_t count; /* streams in the census */
    uint8_t index; /* which one this is */
    uint16_t port;
    uint8_t volume;
    uint8_t reserved;
    char name[SAVANXP_AUDIOD_NAME_BYTES];
};

/* --- The native port --------------------------------------------------------
 *
 * A SUN client connects to this port (sxn_port_connect) and writes records on
 * the request pipe; the daemon answers a LIST with REPLY records on the event
 * pipe. Every record is exactly SAVANXP_AUDIOD_RECORD_BYTES: the kernel pipe
 * holds 8 KiB, eight records, and a non-blocking write of a whole record is
 * all or nothing, so neither side ever sees half of one. A full pipe means
 * the daemon is behind; the client drops the record and counts it, as a UDP
 * client loses a datagram.
 *
 * The daemon reserves each connection a source number in
 * [SAVANXP_AUDIOD_NATIVE_FIRST_PORT, + SAVANXP_AUDIOD_NATIVE_SLOTS), below
 * every port UDP hands out. DECLARE or audio registers that source as a
 * playback stream; control-only connections never enter the census.
 * Closing the pipe ends the connection. */
#define SAVANXP_AUDIOD_PORT_NAME "audiod"
#define SAVANXP_AUDIOD_RECORD_MAGIC 0x53415550u /* "SAUP" */
#define SAVANXP_AUDIOD_RECORD_BYTES 1024u
#define SAVANXP_AUDIOD_RECORD_PAYLOAD (SAVANXP_AUDIOD_RECORD_BYTES - 8u)
#define SAVANXP_AUDIOD_RECORD_MAX_FRAMES \
    ((SAVANXP_AUDIOD_RECORD_PAYLOAD - SAVANXP_AUDIOD_HEADER_BYTES) / 4u)
#define SAVANXP_AUDIOD_NATIVE_FIRST_PORT 1u
#define SAVANXP_AUDIOD_NATIVE_SLOTS 16u

struct savanxp_audiod_record {
    uint32_t magic; /* SAVANXP_AUDIOD_RECORD_MAGIC */
    uint32_t length; /* bytes of `payload` in use */
    unsigned char payload[SAVANXP_AUDIOD_RECORD_PAYLOAD]; /* one datagram */
};

/* Native control extension. Existing audio, LIST and SET_VOLUME messages keep
 * their layouts. A complete snapshot fits one record, so a slow panel cannot
 * assemble a census from different moments or fill eight response records.
 * Levels are absolute S16 peaks (0..32768), after per-stream gain/mute and
 * before kernel master gain. Stream ids distinguish reused source ports.
 */
#define SAVANXP_AUDIOD_MAX_STREAMS 8u
#define SAVANXP_AUDIOD_SNAPSHOT 5u
#define SAVANXP_AUDIOD_SNAPSHOT_REPLY 6u
#define SAVANXP_AUDIOD_STREAM_VOLUME 7u
#define SAVANXP_AUDIOD_STREAM_MUTED 8u
#define SAVANXP_AUDIOD_SELECT_ENDPOINT 9u
#define SAVANXP_AUDIOD_ENDPOINT_REPLY 10u
#define SAVANXP_AUDIOD_JACK_POLICY_QUERY 11u
#define SAVANXP_AUDIOD_JACK_POLICY_SET 12u
#define SAVANXP_AUDIOD_JACK_POLICY_REPLY 13u
#define SAVANXP_AUDIOD_CAPTURE_START 14u
#define SAVANXP_AUDIOD_CAPTURE_STOP 15u
#define SAVANXP_AUDIOD_CAPTURE_REPLY 16u
#define SAVANXP_AUDIOD_CAPTURE_PCM 17u
#define SAVANXP_AUDIOD_PREFERENCE_QUERY 18u
#define SAVANXP_AUDIOD_PREFERENCE_FLUSH 19u
#define SAVANXP_AUDIOD_PREFERENCE_REPLY 20u
#define SAVANXP_AUDIOD_PREFERENCE_ENABLED 1u
#define SAVANXP_AUDIOD_PREFERENCE_DIRTY 2u
#define SAVANXP_AUDIOD_PREFERENCE_SAVING 4u
#define SAVANXP_AUDIOD_PREFERENCE_LOAD_FAILED 8u

struct savanxp_audiod_snapshot_query {
    uint32_t magic;
    uint16_t version;
    uint16_t kind;
    uint32_t request_id;
};
struct savanxp_audiod_stream_state {
    uint32_t id;
    uint16_t port;
    uint8_t volume;
    uint8_t muted;
    uint16_t peak_left;
    uint16_t peak_right;
    char name[SAVANXP_AUDIOD_NAME_BYTES];
    /* The native client's process, as the kernel reported it when the
     * connection was accepted; 0 for an anonymous UDP stream. The shell maps
     * it to that process's window, and so to its icon. */
    uint32_t pid;
};
struct savanxp_audiod_snapshot {
    uint32_t magic;
    uint16_t version;
    uint16_t kind;
    uint32_t request_id;
    uint32_t count;
    uint16_t peak_left;
    uint16_t peak_right;
    struct savanxp_audiod_stream_state streams[SAVANXP_AUDIOD_MAX_STREAMS];
};
struct savanxp_audiod_stream_control {
    uint32_t magic;
    uint16_t version;
    uint16_t kind;
    uint32_t id;
    uint16_t port;
    uint8_t value;
    uint8_t reserved;
};

/* Route changes are acknowledged, including negative kernel errors and the
 * effective connector after rollback. These messages do not register PCM. */
struct savanxp_audiod_endpoint_request {
    uint32_t magic;
    uint16_t version;
    uint16_t kind;
    uint32_t request_id;
    uint32_t direction;
    uint64_t endpoint_id;
};
struct savanxp_audiod_endpoint_reply {
    uint32_t magic;
    uint16_t version;
    uint16_t kind;
    uint32_t request_id;
    int32_t result;
    uint32_t direction;
    uint32_t reserved;
    uint64_t endpoint_id;
};

struct savanxp_audiod_jack_policy_request {
    uint32_t magic;
    uint16_t version;
    uint16_t kind;
    uint32_t request_id;
    uint32_t enabled;
};
struct savanxp_audiod_jack_policy_reply {
    uint32_t magic;
    uint16_t version;
    uint16_t kind;
    uint32_t request_id;
    uint32_t enabled;
    uint32_t supported;
    int32_t result;
    int32_t last_error;
    uint32_t reserved;
};

struct savanxp_audiod_capture_request {
    uint32_t magic;
    uint16_t version;
    uint16_t kind;
    uint32_t request_id;
    uint32_t reserved;
};
struct savanxp_audiod_preference_request {
    uint32_t magic;
    uint16_t version, kind;
    uint32_t request_id, reserved;
};
struct savanxp_audiod_preference_reply {
    uint32_t magic;
    uint16_t version, kind;
    uint32_t request_id;
    int32_t result;
    uint64_t generation, saved_generation;
    uint32_t flags;
    int32_t last_error;
};
struct savanxp_audiod_capture_reply {
    uint32_t magic;
    uint16_t version;
    uint16_t kind;
    uint32_t request_id; /* zero reports an asynchronous capture error */
    int32_t result;
    uint32_t rate_hz;
    uint16_t channels;
    uint16_t bits;
    uint32_t period_bytes;
    uint32_t reserved;
};
struct savanxp_audiod_capture_pcm {
    uint32_t magic;
    uint16_t version;
    uint16_t kind;
    uint64_t frame_index; /* relative to this capture subscription */
    uint32_t frames;
    uint32_t reserved;
    /* Stereo S16 frames follow. A discontinuity is counted, never concealed. */
};
#define SAVANXP_AUDIOD_CAPTURE_MAX_FRAMES \
    ((SAVANXP_AUDIOD_RECORD_PAYLOAD-sizeof(struct savanxp_audiod_capture_pcm))/4u)

/* Wire snapshots must remain atomic within the native record payload. */
typedef char savanxp_audiod_snapshot_fits_record[
    sizeof(struct savanxp_audiod_snapshot) <= SAVANXP_AUDIOD_RECORD_PAYLOAD ? 1 : -1];
