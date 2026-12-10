#ifndef AIRSCREEN_PROTOCOL_H
#define AIRSCREEN_PROTOCOL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#pragma pack(push, 1)

// Magic numbers (Little-Endian)
#define AIRSCREEN_DISCOVERY_MAGIC 0x41534453U // "ASDS"
#define AIRSCREEN_CTRL_MAGIC      0x41534354U // "ASCT"
#define AIRSCREEN_UDP_MAGIC       0x4153U     // "AS"

// Default ports
#define AIRSCREEN_DEFAULT_DISCOVERY_PORT 47890
#define AIRSCREEN_DEFAULT_CONTROL_PORT   47890
#define AIRSCREEN_DEFAULT_MEDIA_PORT     47891
#define AIRSCREEN_MAX_UDP_PACKET_SIZE    1400
#define AIRSCREEN_MAX_VIDEO_FRAG_PAYLOAD 1376

// TCP Control message types
typedef enum AirScreenCtrlMsgType {
    CTRL_HELLO_REQ        = 0x0001,
    CTRL_HELLO_RESP       = 0x0002,
    CTRL_STREAM_START     = 0x0003,
    CTRL_STREAM_READY     = 0x0004,
    CTRL_DISPLAY_RECONFIG = 0x0005,
    CTRL_PATH_MIGRATE     = 0x0006,
    CTRL_HEARTBEAT_PING   = 0x0007,
    CTRL_HEARTBEAT_PONG   = 0x0008,
    CTRL_DISCONNECT       = 0x0009
} AirScreenCtrlMsgType;

// 8-byte TCP Control Header (Little-Endian)
typedef struct AirScreenCtrlHeader {
    uint32_t magic;        // AIRSCREEN_CTRL_MAGIC (0x41534354)
    uint16_t msg_type;     // AirScreenCtrlMsgType
    uint16_t reserved;     // Reserved flags
    uint32_t payload_len;  // UTF-8 JSON payload length in bytes (max 65536)
} AirScreenCtrlHeader;

// UDP packet types
typedef enum AirScreenUdpPktType {
    PKT_VIDEO_FRAG   = 0x01, // H.264 video frame fragment (Host -> Client)
    PKT_CURSOR_POS   = 0x02, // High-frequency hardware cursor position (Host -> Client)
    PKT_CURSOR_SHAPE = 0x03, // Hardware cursor bitmap shape update (Host -> Client)
    PKT_NACK_REQ     = 0x04, // Fragment retransmission request (Client -> Host)
    PKT_PLI_IDR_REQ  = 0x05, // Picture Loss Indication / IDR keyframe request (Client -> Host)
    PKT_PATH_PROBE   = 0x06, // Multipath latency probe packet (Bidirectional)
    PKT_CLIENT_STATS = 0x07, // Receiver-side pipeline timing feedback (Client -> Host)
    PKT_INPUT_EVENT  = 0x08  // Mouse without Borders keyboard/mouse input & edge control (Bidirectional)
} AirScreenUdpPktType;

// Video frame flags
typedef enum AirScreenFrameFlags {
    FRAME_FLAG_KEYFRAME  = (1 << 0), // IDR keyframe (contains SPS/PPS)
    FRAME_FLAG_CONFIG    = (1 << 1), // SPS/PPS configuration header only
    FRAME_FLAG_END_FRAME = (1 << 2), // Last fragment of current frame
    FRAME_FLAG_RETRANS   = (1 << 3)  // Retransmitted fragment in response to NACK
} AirScreenFrameFlags;

// 24-byte UDP Video Fragment Header (Little-Endian)
typedef struct AirScreenVideoFragHeader {
    uint16_t magic;            // AIRSCREEN_UDP_MAGIC (0x4153)
    uint8_t  pkt_type;         // PKT_VIDEO_FRAG (0x01)
    uint8_t  frame_flags;      // AirScreenFrameFlags bitmask
    uint32_t session_id;       // Active streaming session ID
    uint32_t frame_id;         // Monotonically increasing frame sequence number
    uint16_t frag_index;       // Fragment index within current frame (0 .. frag_count - 1)
    uint16_t frag_count;       // Total fragments in current frame
    uint16_t payload_size;     // Payload bytes following header (<= 1376)
    uint16_t reserved;         // Alignment padding
    uint32_t capture_ts_us;    // Relative capture timestamp in microseconds
} AirScreenVideoFragHeader;

// 24-byte UDP High-Frequency Cursor Position Packet (Little-Endian)
typedef struct AirScreenCursorPosPacket {
    uint16_t magic;            // AIRSCREEN_UDP_MAGIC (0x4153)
    uint8_t  pkt_type;         // PKT_CURSOR_POS (0x02)
    uint8_t  visible;          // 1 = visible, 0 = hidden
    uint32_t seq_num;          // Monotonically increasing cursor sequence number
    int32_t  x;                // Cursor X relative to virtual display top-left
    int32_t  y;                // Cursor Y relative to virtual display top-left
    uint32_t shape_hash;       // FNV-1a 32-bit hash of active cursor bitmap
    uint32_t capture_ts_us;    // Relative capture timestamp in microseconds
} AirScreenCursorPosPacket;

// 24-byte receiver timing feedback (Client -> Host). Lets the host display real decode /
// render latency instead of guessing, and lets it react to a receiver that is behind.
typedef struct AirScreenClientStatsPacket {
    uint16_t magic;            // AIRSCREEN_UDP_MAGIC (0x4153)
    uint8_t  pkt_type;         // PKT_CLIENT_STATS (0x07)
    uint8_t  reserved;         // Alignment padding
    uint32_t render_fps_x10;   // Rendered frames per second * 10
    uint32_t decode_us;        // Average H.264 decode time in microseconds
    uint32_t render_us;        // Average video-processor blit + present time in microseconds
    uint32_t dropped_frames;   // Frames discarded (decode queue overflow / awaiting IDR)
    uint32_t queue_depth;      // Frames still queued for decode on the receiver
} AirScreenClientStatsPacket;

// 24-byte RTT path probe packet (Bidirectional)
typedef struct AirScreenPathProbePacket {
    uint16_t magic;            // AIRSCREEN_UDP_MAGIC (0x4153)
    uint8_t  pkt_type;         // PKT_PATH_PROBE (0x06)
    uint8_t  is_pong;          // 0 = Host->Client ping, 1 = Client->Host pong
    uint32_t seq_num;          // Monotonically increasing probe sequence number
    uint64_t host_qpc_us;      // Echoed back verbatim for exact sub-0.1ms RTT
    uint64_t reserved;
} AirScreenPathProbePacket;

// Mouse without Borders input event kinds
typedef enum AirScreenInputKind {
    AS_INPUT_ENTER_REMOTE = 1, // Host -> Client: cursor crossed into Client; param1=normQ16, flags=edge
    AS_INPUT_LEAVE_REMOTE = 2, // Host -> Client: Host recalled cursor or stopped sharing
    AS_INPUT_MOUSE_MOVE   = 3, // Host -> Client: param1=dx, param2=dy
    AS_INPUT_MOUSE_BUTTON = 4, // Host -> Client: flags=AS_BTN_*
    AS_INPUT_MOUSE_WHEEL  = 5, // Host -> Client: param1=delta, flags=0(vertical)|1(horizontal)
    AS_INPUT_KEY_EVENT    = 6, // Host -> Client: param1=vk, param2=scanCode, flags=AS_KEY_FLAG_*
    AS_INPUT_RETURN_HOST  = 7, // Client -> Host: cursor crossed back; param1=normQ16, flags=edge
    AS_INPUT_HEARTBEAT    = 8  // Bidirectional: flags=0(ping)|1(pong)
} AirScreenInputKind;

// Mouse button bitmask flags
#define AS_BTN_LEFT_DOWN   (1U << 0)
#define AS_BTN_LEFT_UP     (1U << 1)
#define AS_BTN_RIGHT_DOWN  (1U << 2)
#define AS_BTN_RIGHT_UP    (1U << 3)
#define AS_BTN_MIDDLE_DOWN (1U << 4)
#define AS_BTN_MIDDLE_UP   (1U << 5)
#define AS_BTN_X1_DOWN     (1U << 6)
#define AS_BTN_X1_UP       (1U << 7)
#define AS_BTN_X2_DOWN     (1U << 8)
#define AS_BTN_X2_UP       (1U << 9)

// Keyboard flags
#define AS_KEY_FLAG_UP       (1U << 0)
#define AS_KEY_FLAG_EXTENDED (1U << 1)

// 24-byte Mouse without Borders UDP Input Packet (Little-Endian)
typedef struct AirScreenInputPacket {
    uint16_t magic;            // AIRSCREEN_UDP_MAGIC (0x4153)
    uint8_t  pkt_type;         // PKT_INPUT_EVENT (0x08)
    uint8_t  input_kind;       // AirScreenInputKind
    uint32_t seq_num;          // Monotonic sequence number
    int32_t  param1;           // dx / norm_q16 / vk / wheel_delta
    int32_t  param2;           // dy / scan_code
    uint32_t flags;            // button/key flags or AirScreenDisplayPosition edge
    uint32_t timestamp_us;     // Low 32-bit QPC microseconds
} AirScreenInputPacket;

#pragma pack(pop)

#ifdef __cplusplus
}
#endif

#endif // AIRSCREEN_PROTOCOL_H
