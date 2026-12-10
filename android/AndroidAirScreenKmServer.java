import android.content.ClipData;
import android.os.Build;
import android.os.IBinder;
import android.system.Os;
import android.system.OsConstants;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.EOFException;
import java.io.FileDescriptor;
import java.io.IOException;
import java.io.OutputStream;
import java.lang.reflect.Method;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.net.SocketTimeoutException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * AirScreen Rootless Android 11+ Virtual Mouse + Keyboard + Clipboard Server.
 *
 * Uses Linux /dev/uhid (via ADB shell / app_process) to register dual virtual USB HID devices:
 *   1. AirScreen Virtual Mouse    (5 buttons + dx/dy + vertical/horizontal wheel)
 *   2. AirScreen Virtual Keyboard (standard 8-byte USB Boot Keyboard with 6KRO + 8 modifiers)
 *
 * Speaks AirScreen's exact 24-byte PKT_INPUT_EVENT & PKT_PATH_PROBE binary wire format over:
 *   - Direct Wi-Fi UDP (default 47891, plus ASDS discovery broadcast to 47890)
 *   - USB ADB TCP-framed tunnel (default 47893 -> adb forward tcp:47893 tcp:47893)
 * And provides bidirectional UTF-8 clipboard sync over TCP (default 47892).
 */
public class AndroidAirScreenKmServer {

    // ---- AirScreen Wire Protocol Constants (must match include/airscreen_protocol.h) ----
    public static final int AIRSCREEN_DISCOVERY_MAGIC = 0x41534453; // "ASDS"
    public static final short AIRSCREEN_UDP_MAGIC = 0x4153;       // "AS"

    public static final byte PKT_PATH_PROBE = 0x06;
    public static final byte PKT_INPUT_EVENT = 0x08;

    public static final int AS_POS_RIGHT = 0;
    public static final int AS_POS_LEFT = 1;
    public static final int AS_POS_TOP = 2;
    public static final int AS_POS_BOTTOM = 3;

    public static final byte AS_INPUT_ENTER_REMOTE = 1;
    public static final byte AS_INPUT_LEAVE_REMOTE = 2;
    public static final byte AS_INPUT_MOUSE_MOVE = 3;
    public static final byte AS_INPUT_MOUSE_BUTTON = 4;
    public static final byte AS_INPUT_MOUSE_WHEEL = 5;
    public static final byte AS_INPUT_KEY_EVENT = 6;
    public static final byte AS_INPUT_RETURN_HOST = 7;
    public static final byte AS_INPUT_HEARTBEAT = 8;

    public static final int AS_BTN_LEFT_DOWN = 1 << 0;
    public static final int AS_BTN_LEFT_UP = 1 << 1;
    public static final int AS_BTN_RIGHT_DOWN = 1 << 2;
    public static final int AS_BTN_RIGHT_UP = 1 << 3;
    public static final int AS_BTN_MIDDLE_DOWN = 1 << 4;
    public static final int AS_BTN_MIDDLE_UP = 1 << 5;
    public static final int AS_BTN_X1_DOWN = 1 << 6;
    public static final int AS_BTN_X1_UP = 1 << 7;
    public static final int AS_BTN_X2_DOWN = 1 << 8;
    public static final int AS_BTN_X2_UP = 1 << 9;

    public static final int AS_KEY_FLAG_UP = 1 << 0;
    public static final int AS_KEY_FLAG_EXTENDED = 1 << 1;

    private static final byte CLIPBOARD_MSG_TEXT = 0x10;
    private static final int MAX_CLIPBOARD_BYTES = 64 * 1024;

    // ---- Linux <linux/uhid.h> Constants ----
    private static final int UHID_DESTROY = 1;
    private static final int UHID_CREATE2 = 11;
    private static final int UHID_INPUT2 = 12;
    private static final int UHID_EVENT_SIZE = 4380;
    private static final short BUS_VIRTUAL = 0x06;

    // 5-byte Mouse HID Descriptor: [buttons(5b + 3b pad), dx, dy, vwheel, hwheel]
    private static final byte[] MOUSE_REPORT_DESC = new byte[] {
        (byte) 0x05, (byte) 0x01, // Usage Page (Generic Desktop)
        (byte) 0x09, (byte) 0x02, // Usage (Mouse)
        (byte) 0xA1, (byte) 0x01, // Collection (Application)
        (byte) 0x09, (byte) 0x01, //   Usage (Pointer)
        (byte) 0xA1, (byte) 0x00, //   Collection (Physical)
        (byte) 0x05, (byte) 0x09, //     Usage Page (Button)
        (byte) 0x19, (byte) 0x01, //     Usage Minimum (Button 1)
        (byte) 0x29, (byte) 0x05, //     Usage Maximum (Button 5)
        (byte) 0x15, (byte) 0x00, //     Logical Minimum (0)
        (byte) 0x25, (byte) 0x01, //     Logical Maximum (1)
        (byte) 0x95, (byte) 0x05, //     Report Count (5)
        (byte) 0x75, (byte) 0x01, //     Report Size (1)
        (byte) 0x81, (byte) 0x02, //     Input (Data, Var, Abs)
        (byte) 0x95, (byte) 0x01, //     Report Count (1)
        (byte) 0x75, (byte) 0x03, //     Report Size (3) padding
        (byte) 0x81, (byte) 0x03, //     Input (Const, Var, Abs)
        (byte) 0x05, (byte) 0x01, //     Usage Page (Generic Desktop)
        (byte) 0x09, (byte) 0x30, //     Usage (X)
        (byte) 0x09, (byte) 0x31, //     Usage (Y)
        (byte) 0x09, (byte) 0x38, //     Usage (Wheel)
        (byte) 0x15, (byte) 0x81, //     Logical Minimum (-127)
        (byte) 0x25, (byte) 0x7F, //     Logical Maximum (127)
        (byte) 0x75, (byte) 0x08, //     Report Size (8)
        (byte) 0x95, (byte) 0x03, //     Report Count (3)
        (byte) 0x81, (byte) 0x06, //     Input (Data, Var, Rel)
        (byte) 0x05, (byte) 0x0C, //     Usage Page (Consumer)
        (byte) 0x0A, (byte) 0x38, (byte) 0x02, // Usage (AC Pan)
        (byte) 0x15, (byte) 0x81, //     Logical Minimum (-127)
        (byte) 0x25, (byte) 0x7F, //     Logical Maximum (127)
        (byte) 0x75, (byte) 0x08, //     Report Size (8)
        (byte) 0x95, (byte) 0x01, //     Report Count (1)
        (byte) 0x81, (byte) 0x06, //     Input (Data, Var, Rel)
        (byte) 0xC0,              //   End Collection
        (byte) 0xC0               // End Collection
    };

    // Standard 8-byte USB Boot Keyboard Descriptor: [modifiers, reserved, k0..k5]
    private static final byte[] KEYBOARD_REPORT_DESC = new byte[] {
        (byte) 0x05, (byte) 0x01, // Usage Page (Generic Desktop)
        (byte) 0x09, (byte) 0x06, // Usage (Keyboard)
        (byte) 0xA1, (byte) 0x01, // Collection (Application)
        (byte) 0x05, (byte) 0x07, //   Usage Page (Keyboard/Keypad)
        (byte) 0x19, (byte) 0xE0, //   Usage Minimum (Left Control)
        (byte) 0x29, (byte) 0xE7, //   Usage Maximum (Right GUI)
        (byte) 0x15, (byte) 0x00, //   Logical Minimum (0)
        (byte) 0x25, (byte) 0x01, //   Logical Maximum (1)
        (byte) 0x75, (byte) 0x01, //   Report Size (1)
        (byte) 0x95, (byte) 0x08, //   Report Count (8)
        (byte) 0x81, (byte) 0x02, //   Input (Data, Var, Abs)
        (byte) 0x95, (byte) 0x01, //   Report Count (1)
        (byte) 0x75, (byte) 0x08, //   Report Size (8) reserved byte
        (byte) 0x81, (byte) 0x01, //   Input (Const)
        (byte) 0x95, (byte) 0x06, //   Report Count (6)
        (byte) 0x75, (byte) 0x08, //   Report Size (8)
        (byte) 0x15, (byte) 0x00, //   Logical Minimum (0)
        (byte) 0x25, (byte) 0x65, //   Logical Maximum (101)
        (byte) 0x05, (byte) 0x07, //   Usage Page (Keyboard/Keypad)
        (byte) 0x19, (byte) 0x00, //   Usage Minimum (0)
        (byte) 0x29, (byte) 0x65, //   Usage Maximum (101)
        (byte) 0x81, (byte) 0x00, //   Input (Data, Array)
        (byte) 0xC0               // End Collection
    };

    // ---- 64-bit sliding window deduplicator matching C++ DiscreteSeqDeduplicator ----
    static final class DiscreteSeqDeduplicator {
        private boolean initialized = false;
        private int maxSeq = 0;
        private long windowMask = 0L;

        public synchronized void reset() {
            initialized = false;
            maxSeq = 0;
            windowMask = 0L;
        }

        public synchronized boolean accept(int seq) {
            if (!initialized) {
                initialized = true;
                maxSeq = seq;
                windowMask = 1L;
                return true;
            }
            int diff = seq - maxSeq;
            if (diff > 0) {
                if (diff < 64) {
                    windowMask = (windowMask << diff) | 1L;
                } else {
                    windowMask = 1L;
                }
                maxSeq = seq;
                return true;
            }
            int age = -diff;
            if (age >= 64) {
                return false;
            }
            long bit = 1L << age;
            if ((windowMask & bit) != 0L) {
                return false;
            }
            windowMask |= bit;
            return true;
        }
    }

    // ---- HID Output Sink (abstracted so --selftest runs without /dev/uhid on Windows) ----
    interface HidDeviceSink {
        void sendMouseReport(byte buttonsMask, int dx, int dy, int vWheel, int hWheel);
        void sendKeyboardReport(byte modifiers, byte[] pressedKeys);
        void close();
    }

    static final class LinuxUhidSink implements HidDeviceSink {
        private final FileDescriptor mouseFd;
        private final FileDescriptor keyFd;

        LinuxUhidSink() throws Exception {
            this.mouseFd = openUhid("AirScreen Virtual Mouse", 0x4EA1, MOUSE_REPORT_DESC);
            this.keyFd = openUhid("AirScreen Virtual Keyboard", 0x4EA2, KEYBOARD_REPORT_DESC);
        }

        private static FileDescriptor openUhid(String name, int pid, byte[] desc) throws Exception {
            FileDescriptor fd = Os.open("/dev/uhid", OsConstants.O_RDWR, 0);
            ByteBuffer buf = ByteBuffer.allocate(UHID_EVENT_SIZE).order(ByteOrder.LITTLE_ENDIAN);
            buf.putInt(0, UHID_CREATE2);
            byte[] nameBytes = name.getBytes(StandardCharsets.UTF_8);
            buf.position(4);
            buf.put(nameBytes, 0, Math.min(nameBytes.length, 127));
            buf.putShort(260, (short) desc.length);
            buf.putShort(262, BUS_VIRTUAL);
            buf.putInt(264, 0x18D1);
            buf.putInt(268, pid);
            buf.putInt(272, 1);
            buf.putInt(276, 0);
            buf.position(280);
            buf.put(desc);
            Os.write(fd, buf.array(), 0, UHID_EVENT_SIZE);
            return fd;
        }

        @Override
        public synchronized void sendMouseReport(byte buttonsMask, int dx, int dy, int vWheel, int hWheel) {
            int remX = dx;
            int remY = dy;
            int remV = vWheel;
            int remH = hWheel;
            do {
                byte sx = (byte) Math.max(-127, Math.min(127, remX));
                byte sy = (byte) Math.max(-127, Math.min(127, remY));
                byte sv = (byte) Math.max(-127, Math.min(127, remV));
                byte sh = (byte) Math.max(-127, Math.min(127, remH));
                remX -= sx;
                remY -= sy;
                remV -= sv;
                remH -= sh;

                ByteBuffer buf = ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN);
                buf.putInt(0, UHID_INPUT2);
                buf.putShort(4, (short) 5);
                buf.put(6, buttonsMask);
                buf.put(7, sx);
                buf.put(8, sy);
                buf.put(9, sv);
                buf.put(10, sh);
                try {
                    Os.write(mouseFd, buf.array(), 0, 11);
                } catch (Exception ignored) {
                }
            } while (remX != 0 || remY != 0 || remV != 0 || remH != 0);
        }

        @Override
        public synchronized void sendKeyboardReport(byte modifiers, byte[] pressedKeys) {
            ByteBuffer buf = ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN);
            buf.putInt(0, UHID_INPUT2);
            buf.putShort(4, (short) 8);
            buf.put(6, modifiers);
            buf.put(7, (byte) 0);
            for (int i = 0; i < 6; i++) {
                buf.put(8 + i, (i < pressedKeys.length) ? pressedKeys[i] : (byte) 0);
            }
            try {
                Os.write(keyFd, buf.array(), 0, 14);
            } catch (Exception ignored) {
            }
        }

        @Override
        public void close() {
            destroyFd(mouseFd);
            destroyFd(keyFd);
        }

        private static void destroyFd(FileDescriptor fd) {
            if (fd == null) return;
            try {
                ByteBuffer buf = ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN);
                buf.putInt(0, UHID_DESTROY);
                Os.write(fd, buf.array(), 0, 4);
                Os.close(fd);
            } catch (Exception ignored) {
            }
        }
    }

    // ---- Reply Channel (either UDP peer or USB TCP tunnel client) ----
    interface PacketReplySender {
        void sendReply(byte[] packet24, boolean redundant);
    }

    // ---- Key Mapping: Win32 Virtual-Key Code -> USB HID Boot Keyboard Usage ID ----
    static int mapWinVkToModifierBit(int vk, boolean extended) {
        switch (vk) {
            case 0xA2: return 0x01; // VK_LCONTROL
            case 0x11: return extended ? 0x10 : 0x01; // VK_CONTROL
            case 0xA3: return 0x10; // VK_RCONTROL
            case 0xA0: return 0x02; // VK_LSHIFT
            case 0x10: return 0x02; // VK_SHIFT
            case 0xA1: return 0x20; // VK_RSHIFT
            case 0xA4: return 0x04; // VK_LMENU (Left Alt)
            case 0x12: return extended ? 0x40 : 0x04; // VK_MENU
            case 0xA5: return 0x40; // VK_RMENU (Right Alt)
            case 0x5B: return 0x08; // VK_LWIN
            case 0x5C: return 0x80; // VK_RWIN
            default: return 0;
        }
    }

    static byte mapWinVkToHidUsage(int vk) {
        if (vk >= 'A' && vk <= 'Z') {
            return (byte) (0x04 + (vk - 'A'));
        }
        if (vk >= '1' && vk <= '9') {
            return (byte) (0x1E + (vk - '1'));
        }
        if (vk == '0') return 0x27;
        if (vk >= 0x70 && vk <= 0x7B) { // F1..F12
            return (byte) (0x3A + (vk - 0x70));
        }
        if (vk >= 0x61 && vk <= 0x69) { // Numpad 1..9
            return (byte) (0x59 + (vk - 0x61));
        }
        switch (vk) {
            case 0x60: return 0x62; // Numpad 0
            case 0x0D: return 0x28; // Enter
            case 0x1B: return 0x29; // Escape (Android Back)
            case 0x08: return 0x2A; // Backspace
            case 0x09: return 0x2B; // Tab
            case 0x20: return 0x2C; // Space
            case 0xBD: return 0x2D; // -_
            case 0xBB: return 0x2E; // =+
            case 0xDB: return 0x2F; // [{
            case 0xDD: return 0x30; // ]}
            case 0xDC: return 0x31; // \|
            case 0xBA: return 0x33; // ;:
            case 0xDE: return 0x34; // '"
            case 0xC0: return 0x35; // `~
            case 0xBC: return 0x36; // ,<
            case 0xBE: return 0x37; // .>
            case 0xBF: return 0x38; // /?
            case 0x14: return 0x39; // Caps Lock
            case 0x2C: return 0x46; // PrintScreen
            case 0x2D: return 0x49; // Insert
            case 0x24: return 0x4A; // Home
            case 0x21: return 0x4B; // Page Up
            case 0x2E: return 0x4C; // Delete
            case 0x23: return 0x4D; // End
            case 0x22: return 0x4E; // Page Down
            case 0x27: return 0x4F; // Right Arrow
            case 0x25: return 0x50; // Left Arrow
            case 0x28: return 0x51; // Down Arrow
            case 0x26: return 0x52; // Up Arrow
            default: return 0;
        }
    }

    // ---- Core Input Session State Machine ----
    static final class PhoneKmSessionEngine {
        private final HidDeviceSink sink;
        private final int screenW;
        private final int screenH;
        private final AtomicInteger returnSeq = new AtomicInteger(1);

        private final DiscreteSeqDeduplicator enterDedup = new DiscreteSeqDeduplicator();
        private final DiscreteSeqDeduplicator leaveDedup = new DiscreteSeqDeduplicator();
        private final DiscreteSeqDeduplicator buttonDedup = new DiscreteSeqDeduplicator();
        private final DiscreteSeqDeduplicator keyDedup = new DiscreteSeqDeduplicator();

        private boolean remoteActive = false;
        private int hostRemoteEdge = AS_POS_RIGHT;
        private int edgeThresholdPx = 24;
        private int curX = 0;
        private int curY = 0;
        private int edgePushAccum = 0;
        private long enterTimeMs = 0L;

        private byte mouseButtonsMask = 0;
        private int keyModMask = 0;
        private final byte[] keySlots = new byte[6];
        private int wheelFracAccum = 0;

        PhoneKmSessionEngine(HidDeviceSink sink, int screenW, int screenH) {
            this.sink = sink;
            this.screenW = Math.max(320, screenW);
            this.screenH = Math.max(320, screenH);
        }

        public synchronized boolean isRemoteActive() {
            return remoteActive;
        }

        public synchronized int getCurX() {
            return curX;
        }

        public synchronized int getCurY() {
            return curY;
        }

        public synchronized void handlePacket(byte[] pkt, int len, PacketReplySender replySender, long nowMs) {
            if (len < 24) return;
            ByteBuffer bb = ByteBuffer.wrap(pkt, 0, len).order(ByteOrder.LITTLE_ENDIAN);
            short magic = bb.getShort(0);
            if (magic != AIRSCREEN_UDP_MAGIC) return;

            byte pktType = bb.get(2);
            if (pktType == PKT_PATH_PROBE) {
                byte isPong = bb.get(3);
                if (isPong == 0 && replySender != null) {
                    byte[] pong = Arrays.copyOf(pkt, 24);
                    pong[3] = 1;
                    replySender.sendReply(pong, false);
                }
                return;
            }
            if (pktType != PKT_INPUT_EVENT) return;

            byte kind = bb.get(3);
            int seq = bb.getInt(4);
            int param1 = bb.getInt(8);
            int param2 = bb.getInt(12);
            int flags = bb.getInt(16);

            switch (kind) {
                case AS_INPUT_HEARTBEAT:
                    if (flags == 0 && replySender != null) {
                        byte[] pong = new byte[24];
                        ByteBuffer pb = ByteBuffer.wrap(pong).order(ByteOrder.LITTLE_ENDIAN);
                        pb.putShort(0, AIRSCREEN_UDP_MAGIC);
                        pb.put(2, PKT_INPUT_EVENT);
                        pb.put(3, AS_INPUT_HEARTBEAT);
                        pb.putInt(4, seq);
                        pb.putInt(16, 1);
                        replySender.sendReply(pong, false);
                    }
                    break;

                case AS_INPUT_ENTER_REMOTE:
                    if (!enterDedup.accept(seq)) return;
                    releaseAllHeld();
                    hostRemoteEdge = (flags >= 0 && flags <= 3) ? flags : AS_POS_RIGHT;
                    edgeThresholdPx = (param2 >= 4 && param2 <= 120) ? param2 : 24;
                    int normQ16 = Math.max(0, Math.min(65535, param1));
                    positionAtEntryEdge(hostRemoteEdge, normQ16);
                    edgePushAccum = 0;
                    enterTimeMs = nowMs;
                    remoteActive = true;
                    break;

                case AS_INPUT_LEAVE_REMOTE:
                    if (!leaveDedup.accept(seq)) return;
                    releaseAllHeld();
                    remoteActive = false;
                    edgePushAccum = 0;
                    break;

                case AS_INPUT_MOUSE_MOVE:
                    if (!remoteActive) return;
                    handleMouseMove(param1, param2, replySender, nowMs);
                    break;

                case AS_INPUT_MOUSE_BUTTON:
                    if (!remoteActive || !buttonDedup.accept(seq)) return;
                    handleMouseButton(flags);
                    break;

                case AS_INPUT_MOUSE_WHEEL:
                    if (!remoteActive) return;
                    handleMouseWheel(param1, flags != 0);
                    break;

                case AS_INPUT_KEY_EVENT:
                    if (!remoteActive || !keyDedup.accept(seq)) return;
                    handleKeyEvent(param1, flags);
                    break;

                default:
                    break;
            }
        }

        private void positionAtEntryEdge(int edge, int normQ16) {
            int spanX = Math.max(1, screenW - 1);
            int spanY = Math.max(1, screenH - 1);
            int startX;
            int startY;
            int pushX = 0;
            int pushY = 0;
            switch (edge) {
                case AS_POS_LEFT:
                    startX = Math.max(0, screenW - 5);
                    startY = (int) ((normQ16 * (long) spanY) / 65535L);
                    pushX = screenW + 80;
                    break;
                case AS_POS_TOP:
                    startX = (int) ((normQ16 * (long) spanX) / 65535L);
                    startY = Math.max(0, screenH - 5);
                    pushY = screenH + 80;
                    break;
                case AS_POS_BOTTOM:
                    startX = (int) ((normQ16 * (long) spanX) / 65535L);
                    startY = 4;
                    pushY = -(screenH + 80);
                    break;
                case AS_POS_RIGHT:
                default:
                    startX = 4;
                    startY = (int) ((normQ16 * (long) spanY) / 65535L);
                    pushX = -(screenW + 80);
                    break;
            }
            curX = Math.max(0, Math.min(screenW - 1, startX));
            curY = Math.max(0, Math.min(screenH - 1, startY));
            // Park UHID cursor deterministically at opposite bounds then offset to exact entry edge
            int preX = (pushX != 0) ? pushX : -(screenW + 80);
            int preY = (pushY != 0) ? pushY : -(screenH + 80);
            sink.sendMouseReport((byte) 0, preX, preY, 0, 0);
            int offX = (edge == AS_POS_LEFT) ? -4 : (edge == AS_POS_RIGHT ? 4 : curX);
            int offY = (edge == AS_POS_TOP) ? -4 : (edge == AS_POS_BOTTOM ? 4 : curY);
            sink.sendMouseReport((byte) 0, offX, offY, 0, 0);
        }

        private void handleMouseMove(int dx, int dy, PacketReplySender replySender, long nowMs) {
            if (dx == 0 && dy == 0) return;

            int nextX = curX + dx;
            int nextY = curY + dy;
            boolean graceExpired = (nowMs - enterTimeMs >= 150L);
            boolean crossedBack = false;

            if (graceExpired) {
                switch (hostRemoteEdge) {
                    case AS_POS_RIGHT:
                        if (nextX <= 0 && dx < 0) {
                            edgePushAccum += (-nextX > 0 ? -nextX : -dx);
                            crossedBack = edgePushAccum >= edgeThresholdPx;
                        } else {
                            edgePushAccum = 0;
                        }
                        break;
                    case AS_POS_LEFT:
                        if (nextX >= screenW - 1 && dx > 0) {
                            int over = nextX - (screenW - 1);
                            edgePushAccum += (over > 0 ? over : dx);
                            crossedBack = edgePushAccum >= edgeThresholdPx;
                        } else {
                            edgePushAccum = 0;
                        }
                        break;
                    case AS_POS_TOP:
                        if (nextY >= screenH - 1 && dy > 0) {
                            int over = nextY - (screenH - 1);
                            edgePushAccum += (over > 0 ? over : dy);
                            crossedBack = edgePushAccum >= edgeThresholdPx;
                        } else {
                            edgePushAccum = 0;
                        }
                        break;
                    case AS_POS_BOTTOM:
                        if (nextY <= 0 && dy < 0) {
                            edgePushAccum += (-nextY > 0 ? -nextY : -dy);
                            crossedBack = edgePushAccum >= edgeThresholdPx;
                        } else {
                            edgePushAccum = 0;
                        }
                        break;
                    default:
                        break;
                }
            }

            if (crossedBack) {
                int clampedY = Math.max(0, Math.min(screenH - 1, nextY));
                int clampedX = Math.max(0, Math.min(screenW - 1, nextX));
                int normQ16;
                if (hostRemoteEdge == AS_POS_RIGHT || hostRemoteEdge == AS_POS_LEFT) {
                    normQ16 = (int) ((clampedY * 65535L) / Math.max(1, screenH - 1));
                } else {
                    normQ16 = (int) ((clampedX * 65535L) / Math.max(1, screenW - 1));
                }
                releaseAllHeld();
                remoteActive = false;
                edgePushAccum = 0;

                if (replySender != null) {
                    byte[] ret = new byte[24];
                    ByteBuffer rb = ByteBuffer.wrap(ret).order(ByteOrder.LITTLE_ENDIAN);
                    rb.putShort(0, AIRSCREEN_UDP_MAGIC);
                    rb.put(2, PKT_INPUT_EVENT);
                    rb.put(3, AS_INPUT_RETURN_HOST);
                    rb.putInt(4, returnSeq.getAndIncrement());
                    rb.putInt(8, normQ16);
                    rb.putInt(16, hostRemoteEdge);
                    replySender.sendReply(ret, true);
                }
                return;
            }

            curX = Math.max(0, Math.min(screenW - 1, nextX));
            curY = Math.max(0, Math.min(screenH - 1, nextY));
            sink.sendMouseReport(mouseButtonsMask, dx, dy, 0, 0);
        }

        private void handleMouseButton(int flags) {
            if ((flags & AS_BTN_LEFT_DOWN) != 0) mouseButtonsMask |= 0x01;
            else if ((flags & AS_BTN_LEFT_UP) != 0) mouseButtonsMask &= ~0x01;
            else if ((flags & AS_BTN_RIGHT_DOWN) != 0) mouseButtonsMask |= 0x02;
            else if ((flags & AS_BTN_RIGHT_UP) != 0) mouseButtonsMask &= ~0x02;
            else if ((flags & AS_BTN_MIDDLE_DOWN) != 0) mouseButtonsMask |= 0x04;
            else if ((flags & AS_BTN_MIDDLE_UP) != 0) mouseButtonsMask &= ~0x04;
            else if ((flags & AS_BTN_X1_DOWN) != 0) mouseButtonsMask |= 0x08;
            else if ((flags & AS_BTN_X1_UP) != 0) mouseButtonsMask &= ~0x08;
            else if ((flags & AS_BTN_X2_DOWN) != 0) mouseButtonsMask |= 0x10;
            else if ((flags & AS_BTN_X2_UP) != 0) mouseButtonsMask &= ~0x10;
            sink.sendMouseReport(mouseButtonsMask, 0, 0, 0, 0);
        }

        private void handleMouseWheel(int delta, boolean horizontal) {
            wheelFracAccum += delta;
            int ticks = wheelFracAccum / 120;
            if (ticks == 0 && Math.abs(delta) >= 30) {
                ticks = (delta > 0) ? 1 : -1;
                wheelFracAccum = 0;
            } else {
                wheelFracAccum -= ticks * 120;
            }
            if (ticks != 0) {
                if (horizontal) {
                    sink.sendMouseReport(mouseButtonsMask, 0, 0, 0, ticks);
                } else {
                    sink.sendMouseReport(mouseButtonsMask, 0, 0, ticks, 0);
                }
            }
        }

        private void handleKeyEvent(int vk, int flags) {
            boolean isUp = (flags & AS_KEY_FLAG_UP) != 0;
            boolean extended = (flags & AS_KEY_FLAG_EXTENDED) != 0;

            int modBit = mapWinVkToModifierBit(vk, extended);
            if (modBit != 0) {
                if (isUp) keyModMask &= ~modBit;
                else keyModMask |= modBit;
                sink.sendKeyboardReport((byte) keyModMask, keySlots);
                return;
            }

            byte usage = mapWinVkToHidUsage(vk);
            if (usage == 0) return;

            if (isUp) {
                for (int i = 0; i < keySlots.length; i++) {
                    if (keySlots[i] == usage) keySlots[i] = 0;
                }
            } else {
                boolean present = false;
                for (byte k : keySlots) {
                    if (k == usage) {
                        present = true;
                        break;
                    }
                }
                if (!present) {
                    for (int i = 0; i < keySlots.length; i++) {
                        if (keySlots[i] == 0) {
                            keySlots[i] = usage;
                            break;
                        }
                    }
                }
            }
            sink.sendKeyboardReport((byte) keyModMask, keySlots);
        }

        public synchronized void releaseAllHeld() {
            if (mouseButtonsMask != 0) {
                mouseButtonsMask = 0;
                sink.sendMouseReport((byte) 0, 0, 0, 0, 0);
            }
            boolean anyKey = (keyModMask != 0);
            for (byte k : keySlots) {
                if (k != 0) {
                    anyKey = true;
                    break;
                }
            }
            if (anyKey) {
                keyModMask = 0;
                Arrays.fill(keySlots, (byte) 0);
                sink.sendKeyboardReport((byte) 0, keySlots);
            }
        }
    }

    // ---- Android Reflection Clipboard Bridge ----
    static final class AndroidClipboardAccessor {
        private final Object service;
        private Method getMethod;
        private int getKind = 0;
        private Method setMethod;
        private int setKind = 0;

        AndroidClipboardAccessor() {
            Object svc = null;
            try {
                Class<?> smCls = Class.forName("android.os.ServiceManager");
                Method getSvc = smCls.getMethod("getService", String.class);
                IBinder binder = (IBinder) getSvc.invoke(null, "clipboard");
                if (binder != null) {
                    Class<?> stubCls = Class.forName("android.content.IClipboard$Stub");
                    Method asIntf = stubCls.getMethod("asInterface", IBinder.class);
                    svc = asIntf.invoke(null, binder);
                }
            } catch (Throwable ignored) {
            }
            this.service = svc;
            if (svc != null) {
                resolveMethods(svc.getClass());
            }
        }

        private void resolveMethods(Class<?> cls) {
            for (Method m : cls.getMethods()) {
                if ("getPrimaryClip".equals(m.getName())) {
                    Class<?>[] pt = m.getParameterTypes();
                    if (pt.length == 2 && pt[0] == String.class && pt[1] == int.class) {
                        getMethod = m; getKind = 2; break;
                    } else if (pt.length == 3 && pt[0] == String.class && pt[1] == String.class && pt[2] == int.class) {
                        getMethod = m; getKind = 3; break;
                    } else if (pt.length == 4 && pt[0] == String.class && pt[1] == String.class && pt[2] == int.class && pt[3] == int.class) {
                        getMethod = m; getKind = 4; break;
                    }
                }
            }
            for (Method m : cls.getMethods()) {
                if ("setPrimaryClip".equals(m.getName())) {
                    Class<?>[] pt = m.getParameterTypes();
                    if (pt.length == 3 && pt[1] == String.class && pt[2] == int.class) {
                        setMethod = m; setKind = 3; break;
                    } else if (pt.length == 4 && pt[1] == String.class && pt[2] == String.class && pt[3] == int.class) {
                        setMethod = m; setKind = 4; break;
                    } else if (pt.length == 5 && pt[1] == String.class && pt[2] == String.class && pt[3] == int.class && pt[4] == int.class) {
                        setMethod = m; setKind = 5; break;
                    }
                }
            }
        }

        public synchronized String readText() {
            if (service == null || getMethod == null) return null;
            try {
                Object clipObj;
                if (getKind == 2) clipObj = getMethod.invoke(service, "com.android.shell", 0);
                else if (getKind == 3) clipObj = getMethod.invoke(service, "com.android.shell", null, 0);
                else clipObj = getMethod.invoke(service, "com.android.shell", null, 0, 0);
                if (clipObj instanceof ClipData) {
                    ClipData cd = (ClipData) clipObj;
                    if (cd.getItemCount() > 0 && cd.getItemAt(0).getText() != null) {
                        return cd.getItemAt(0).getText().toString();
                    }
                }
            } catch (Throwable ignored) {
            }
            return null;
        }

        public synchronized boolean writeText(String text) {
            if (service == null || setMethod == null || text == null) return false;
            try {
                ClipData cd = ClipData.newPlainText("AirScreen", text);
                if (setKind == 3) setMethod.invoke(service, cd, "com.android.shell", 0);
                else if (setKind == 4) setMethod.invoke(service, cd, "com.android.shell", null, 0);
                else setMethod.invoke(service, cd, "com.android.shell", null, 0, 0);
                return true;
            } catch (Throwable ignored) {
                return false;
            }
        }
    }

    // ---- Clipboard Binary Framing: [byte 0x10][uint32_le len][utf8 bytes] ----
    static byte[] encodeClipboardFrame(String text) {
        byte[] utf8 = (text == null ? "" : text).getBytes(StandardCharsets.UTF_8);
        if (utf8.length > MAX_CLIPBOARD_BYTES) {
            utf8 = Arrays.copyOf(utf8, MAX_CLIPBOARD_BYTES);
        }
        ByteBuffer bb = ByteBuffer.allocate(5 + utf8.length).order(ByteOrder.LITTLE_ENDIAN);
        bb.put(0, CLIPBOARD_MSG_TEXT);
        bb.putInt(1, utf8.length);
        bb.position(5);
        bb.put(utf8);
        return bb.array();
    }

    static String readClipboardFrame(DataInputStream dis) throws IOException {
        int type = dis.read();
        if (type < 0) throw new EOFException();
        byte[] lenBytes = new byte[4];
        dis.readFully(lenBytes);
        int len = ByteBuffer.wrap(lenBytes).order(ByteOrder.LITTLE_ENDIAN).getInt();
        if (type != CLIPBOARD_MSG_TEXT || len < 0 || len > MAX_CLIPBOARD_BYTES) {
            throw new IOException("Invalid clipboard frame: type=" + type + " len=" + len);
        }
        byte[] payload = new byte[len];
        dis.readFully(payload);
        return new String(payload, StandardCharsets.UTF_8);
    }

    // ---- Runtime Orchestrator ----
    private static volatile boolean running = true;

    public static void main(String[] args) throws Exception {
        if (args.length > 0 && "--selftest".equals(args[0])) {
            runSelfTest();
            return;
        }

        int udpPort = args.length > 0 ? Integer.parseInt(args[0]) : 47891;
        int discoveryPort = args.length > 1 ? Integer.parseInt(args[1]) : 47890;
        int clipboardPort = args.length > 2 ? Integer.parseInt(args[2]) : 47892;
        int usbTunnelPort = args.length > 3 ? Integer.parseInt(args[3]) : 47893;
        int screenW = args.length > 4 ? Integer.parseInt(args[4]) : 1080;
        int screenH = args.length > 5 ? Integer.parseInt(args[5]) : 2400;

        LinuxUhidSink sink = new LinuxUhidSink();
        PhoneKmSessionEngine engine = new PhoneKmSessionEngine(sink, screenW, screenH);
        AndroidClipboardAccessor clipAccessor = new AndroidClipboardAccessor();
        Runtime.getRuntime().addShutdownHook(new Thread(() -> {
            running = false;
            engine.releaseAllHeld();
            sink.close();
        }));

        // 1. Direct Wi-Fi UDP server
        DatagramSocket udpSock = new DatagramSocket(udpPort);
        udpSock.setSoTimeout(250);
        Thread udpThread = new Thread(() -> {
            byte[] buf = new byte[128];
            while (running) {
                try {
                    DatagramPacket dp = new DatagramPacket(buf, buf.length);
                    udpSock.receive(dp);
                    final InetAddress peerAddr = dp.getAddress();
                    final int peerPort = dp.getPort();
                    engine.handlePacket(dp.getData(), dp.getLength(), (pkt24, redundant) -> {
                        try {
                            DatagramPacket out = new DatagramPacket(pkt24, pkt24.length, peerAddr, peerPort);
                            udpSock.send(out);
                            if (redundant) udpSock.send(out);
                        } catch (IOException ignored) {
                        }
                    }, System.currentTimeMillis());
                } catch (SocketTimeoutException ignored) {
                } catch (IOException e) {
                    if (running) e.printStackTrace();
                    break;
                }
            }
        }, "AirScreen-UDP-Input");
        udpThread.setDaemon(true);
        udpThread.start();

        // 2. Periodic ASDS Discovery broadcast so Host finds Android over Wi-Fi too
        Thread announceThread = new Thread(() -> {
            String modelName = Build.MODEL != null && !Build.MODEL.isEmpty() ? Build.MODEL : "Android-Phone";
            byte[] payload = (modelName + " (Android 手机)").getBytes(StandardCharsets.UTF_8);
            byte[] pkt = new byte[4 + payload.length];
            ByteBuffer.wrap(pkt, 0, 4).order(ByteOrder.LITTLE_ENDIAN).putInt(0, AIRSCREEN_DISCOVERY_MAGIC);
            System.arraycopy(payload, 0, pkt, 4, payload.length);
            try {
                udpSock.setBroadcast(true);
                InetAddress bcast = InetAddress.getByName("255.255.255.255");
                while (running) {
                    try {
                        udpSock.send(new DatagramPacket(pkt, pkt.length, bcast, discoveryPort));
                    } catch (IOException ignored) {
                    }
                    Thread.sleep(1500);
                }
            } catch (Exception ignored) {
            }
        }, "AirScreen-ASDS-Announce");
        announceThread.setDaemon(true);
        announceThread.start();

        // 3. USB ADB TCP Tunnel server ([uint16_le len][raw pkt]) on usbTunnelPort
        ServerSocket tunnelServer = new ServerSocket(usbTunnelPort);
        Thread tunnelThread = new Thread(() -> {
            while (running) {
                try {
                    final Socket sock = tunnelServer.accept();
                    sock.setTcpNoDelay(true);
                    Thread clientHandler = new Thread(() -> {
                        try (sock) {
                            DataInputStream dis = new DataInputStream(new BufferedInputStream(sock.getInputStream()));
                            OutputStream out = sock.getOutputStream();
                            final Object writeLock = new Object();
                            PacketReplySender sender = (pkt24, redundant) -> {
                                synchronized (writeLock) {
                                    try {
                                        byte[] frame = new byte[2 + pkt24.length];
                                        ByteBuffer.wrap(frame, 0, 2).order(ByteOrder.LITTLE_ENDIAN)
                                            .putShort(0, (short) pkt24.length);
                                        System.arraycopy(pkt24, 0, frame, 2, pkt24.length);
                                        out.write(frame);
                                        if (redundant) out.write(frame);
                                        out.flush();
                                    } catch (IOException ignored) {
                                    }
                                }
                            };
                            byte[] hdr = new byte[2];
                            while (running) {
                                dis.readFully(hdr);
                                int len = ByteBuffer.wrap(hdr).order(ByteOrder.LITTLE_ENDIAN).getShort() & 0xFFFF;
                                if (len <= 0 || len > 512) break;
                                byte[] buf = new byte[len];
                                dis.readFully(buf);
                                engine.handlePacket(buf, len, sender, System.currentTimeMillis());
                            }
                        } catch (IOException ignored) {
                        }
                    }, "AirScreen-USB-Tunnel-Client");
                    clientHandler.setDaemon(true);
                    clientHandler.start();
                } catch (IOException e) {
                    if (running) e.printStackTrace();
                    break;
                }
            }
        }, "AirScreen-USB-Tunnel");
        tunnelThread.setDaemon(true);
        tunnelThread.start();

        // 4. Bidirectional Clipboard Sync Server on clipboardPort
        ServerSocket clipServer = new ServerSocket(clipboardPort);
        final CopyOnWriteArrayList<Socket> clipClients = new CopyOnWriteArrayList<>();
        final String[] lastClipHolder = new String[] { "" };
        Thread clipAcceptThread = new Thread(() -> {
            while (running) {
                try {
                    final Socket cSock = clipServer.accept();
                    cSock.setTcpNoDelay(true);
                    clipClients.add(cSock);
                    Thread reader = new Thread(() -> {
                        try {
                            DataInputStream dis = new DataInputStream(new BufferedInputStream(cSock.getInputStream()));
                            while (running) {
                                String incoming = readClipboardFrame(dis);
                                if (!incoming.equals(lastClipHolder[0])) {
                                    lastClipHolder[0] = incoming;
                                    clipAccessor.writeText(incoming);
                                }
                            }
                        } catch (IOException ignored) {
                        } finally {
                            clipClients.remove(cSock);
                            try { cSock.close(); } catch (IOException ignored) {}
                        }
                    }, "AirScreen-Clip-Reader");
                    reader.setDaemon(true);
                    reader.start();
                } catch (IOException e) {
                    if (running) e.printStackTrace();
                    break;
                }
            }
        }, "AirScreen-Clipboard-Server");
        clipAcceptThread.setDaemon(true);
        clipAcceptThread.start();

        Thread clipPollThread = new Thread(() -> {
            while (running) {
                try {
                    if (!clipClients.isEmpty()) {
                        String cur = clipAccessor.readText();
                        if (cur != null && !cur.isEmpty() && !cur.equals(lastClipHolder[0])) {
                            lastClipHolder[0] = cur;
                            byte[] frame = encodeClipboardFrame(cur);
                            for (Socket s : clipClients) {
                                try {
                                    OutputStream os = s.getOutputStream();
                                    synchronized (s) {
                                        os.write(frame);
                                        os.flush();
                                    }
                                } catch (IOException ignored) {
                                }
                            }
                        }
                    }
                    Thread.sleep(400);
                } catch (InterruptedException ignored) {
                    break;
                }
            }
        }, "AirScreen-Clip-Poll");
        clipPollThread.setDaemon(true);
        clipPollThread.start();

        System.out.println("READY udp=" + udpPort + " clip=" + clipboardPort + " usb=" + usbTunnelPort
            + " size=" + screenW + "x" + screenH);
        System.out.flush();

        while (running) {
            Thread.sleep(1000);
        }
    }

    // ---- Offline Headless Self-Test (--selftest) ----
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError("SELFTEST FAILED: " + msg);
    }

    private static byte[] buildInputPkt(byte kind, int seq, int p1, int p2, int flags) {
        byte[] b = new byte[24];
        ByteBuffer bb = ByteBuffer.wrap(b).order(ByteOrder.LITTLE_ENDIAN);
        bb.putShort(0, AIRSCREEN_UDP_MAGIC);
        bb.put(2, PKT_INPUT_EVENT);
        bb.put(3, kind);
        bb.putInt(4, seq);
        bb.putInt(8, p1);
        bb.putInt(12, p2);
        bb.putInt(16, flags);
        return b;
    }

    private static void runSelfTest() throws Exception {
        System.out.println("Running AndroidAirScreenKmServer --selftest ...");
        final List<String> events = new ArrayList<>();
        final int[] lastMouseSum = new int[5];
        final byte[] lastMod = new byte[1];
        final byte[] lastKeys = new byte[6];

        HidDeviceSink mockSink = new HidDeviceSink() {
            @Override
            public void sendMouseReport(byte buttonsMask, int dx, int dy, int vWheel, int hWheel) {
                lastMouseSum[0] = buttonsMask & 0xFF;
                lastMouseSum[1] += dx;
                lastMouseSum[2] += dy;
                lastMouseSum[3] += vWheel;
                lastMouseSum[4] += hWheel;
                events.add("M:" + buttonsMask + "," + dx + "," + dy + "," + vWheel + "," + hWheel);
            }

            @Override
            public void sendKeyboardReport(byte modifiers, byte[] pressedKeys) {
                lastMod[0] = modifiers;
                System.arraycopy(pressedKeys, 0, lastKeys, 0, 6);
                events.add("K:" + (modifiers & 0xFF) + ":" + (pressedKeys[0] & 0xFF));
            }

            @Override
            public void close() {}
        };

        // 1. Dedup checks
        DiscreteSeqDeduplicator dedup = new DiscreteSeqDeduplicator();
        check(dedup.accept(1), "seq 1");
        check(!dedup.accept(1), "dup 1 blocked");
        check(dedup.accept(3) && dedup.accept(2) && !dedup.accept(2), "out-of-order dedup");

        // 2. Enter right edge -> move -> button/wheel/key -> push left past threshold -> RETURN_HOST
        PhoneKmSessionEngine eng = new PhoneKmSessionEngine(mockSink, 1080, 2400);
        final List<byte[]> replies = new ArrayList<>();
        PacketReplySender collector = (pkt, red) -> {
            replies.add(pkt);
            if (red) replies.add(pkt);
        };

        long t0 = 1000L;
        eng.handlePacket(buildInputPkt(AS_INPUT_ENTER_REMOTE, 1, 32768, 24, AS_POS_RIGHT), 24, collector, t0);
        check(eng.isRemoteActive(), "entered phone");
        check(eng.getCurX() == 4 && Math.abs(eng.getCurY() - 1200) <= 2, "entry midpoint on phone");

        // Redundant duplicate ENTER seq=1 must be ignored
        eng.handlePacket(buildInputPkt(AS_INPUT_ENTER_REMOTE, 1, 0, 24, AS_POS_RIGHT), 24, collector, t0 + 5);
        check(eng.getCurX() == 4 && Math.abs(eng.getCurY() - 1200) <= 2, "dup ENTER ignored");

        // Mouse move, click, wheel, Ctrl+C
        eng.handlePacket(buildInputPkt(AS_INPUT_MOUSE_MOVE, 2, 100, -50, 0), 24, collector, t0 + 10);
        check(eng.getCurX() == 104 && Math.abs(eng.getCurY() - 1150) <= 2, "relative move tracked");

        eng.handlePacket(buildInputPkt(AS_INPUT_MOUSE_BUTTON, 3, 0, 0, AS_BTN_LEFT_DOWN), 24, collector, t0 + 20);
        eng.handlePacket(buildInputPkt(AS_INPUT_MOUSE_BUTTON, 3, 0, 0, AS_BTN_LEFT_DOWN), 24, collector, t0 + 21);
        check(lastMouseSum[0] == 1, "left button down");

        eng.handlePacket(buildInputPkt(AS_INPUT_MOUSE_WHEEL, 4, 120, 0, 0), 24, collector, t0 + 25);
        check(lastMouseSum[3] == 1, "wheel +1");

        // Ctrl+C then release
        eng.handlePacket(buildInputPkt(AS_INPUT_KEY_EVENT, 5, 0xA2, 0, 0), 24, collector, t0 + 30); // LCtrl down
        eng.handlePacket(buildInputPkt(AS_INPUT_KEY_EVENT, 6, 'C', 0, 0), 24, collector, t0 + 31);  // C down
        check(lastMod[0] == 0x01 && lastKeys[0] == 0x06, "HID LCtrl+C pressed");

        // Push left after 150ms grace window past edgeThresholdPx=24 -> RETURN_HOST + release all held
        eng.handlePacket(buildInputPkt(AS_INPUT_MOUSE_MOVE, 7, -140, 0, 0), 24, collector, t0 + 200);
        check(!eng.isRemoteActive(), "returned to PC after left edge push");
        check(!replies.isEmpty() && replies.get(0)[3] == AS_INPUT_RETURN_HOST, "RETURN_HOST emitted");
        check(lastMouseSum[0] == 0 && lastMod[0] == 0 && lastKeys[0] == 0, "all held inputs released on return");

        // 3. Clipboard framing round-trip check
        byte[] framed = encodeClipboardFrame("AirScreen 手机剪贴板测试 123");
        try (java.io.ByteArrayInputStream bais = new java.io.ByteArrayInputStream(framed);
             DataInputStream dis = new DataInputStream(bais)) {
            String decoded = readClipboardFrame(dis);
            check("AirScreen 手机剪贴板测试 123".equals(decoded), "clipboard UTF-8 framing");
        }

        // 4. Reverse edge (Phone on TOP -> return on BOTTOM push)
        replies.clear();
        eng.handlePacket(buildInputPkt(AS_INPUT_ENTER_REMOTE, 10, 32768, 20, AS_POS_TOP), 24, collector, t0 + 300);
        check(eng.isRemoteActive() && eng.getCurY() == 2395, "TOP entry starts at phone bottom");
        eng.handlePacket(buildInputPkt(AS_INPUT_MOUSE_MOVE, 11, 0, 35, 0), 24, collector, t0 + 500);
        check(!eng.isRemoteActive() && !replies.isEmpty() && replies.get(0)[3] == AS_INPUT_RETURN_HOST, "TOP return on bottom push");

        System.out.println("ANDROID_KM_SELFTEST_OK");
    }
}
