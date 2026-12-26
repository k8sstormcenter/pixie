package io.coroot.agent;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import javax.net.ssl.SSLEngineResult;

public class EngineHooks {
    private static final int RECORD_TAG_SIZE = 24;
    // Stands for the position of a buffer that a call leaves out.
    private static final int UNUSED = -1;

    // Returns the position of every buffer before a call, or null for arguments that the JDK rejects.
    // The call moves the positions over the data that it takes from the buffers or puts into them.
    public static int[] mark(ByteBuffer[] bufs, int offset, int length) {
        try {
            if (bufs == null || offset < 0 || length < 0 || offset > bufs.length - length) return null;
            int[] positions = new int[offset + length];
            for (int i = 0; i < positions.length; i++) {
                positions[i] = i < offset ? UNUSED : bufs[i].position();
            }
            return positions;
        } catch (Throwable ignored) {
            return null;
        }
    }

    public static long recordTag(ByteBuffer src) {
        try {
            if (src == null || src.remaining() < RECORD_TAG_SIZE) return 0;
            int pos = src.position();
            long a = src.getLong(pos), b = src.getLong(pos + 8), c = src.getLong(pos + 16);
            if (src.order() == ByteOrder.BIG_ENDIAN) {
                a = Long.reverseBytes(a);
                b = Long.reverseBytes(b);
                c = Long.reverseBytes(c);
            }
            return a ^ Long.rotateLeft(b, 17) ^ Long.rotateLeft(c, 31);
        } catch (Throwable ignored) {
            return 0;
        }
    }

    public static void onWrap(Object engine, SSLEngineResult result, ByteBuffer[] srcs, int[] positions) {
        try {
            if (result == null || positions == null) return;
            int id = System.identityHashCode(engine);
            int left = result.bytesConsumed();
            for (int i = 0; i < positions.length && left > 0; i++) {
                if (positions[i] == UNUSED) continue;
                ByteBuffer b = srcs[i];
                int start = positions[i];
                int len = Math.min(left, b.position() - start);
                if (len <= 0) continue;
                if (b.hasArray()) {
                    NativeBridge.tlsEngineWrite(id, b.array(), b.arrayOffset() + start, len);
                } else if (b.isDirect()) {
                    NativeBridge.tlsEngineWriteDirect(id, b, start, len);
                } else {
                    NativeBridge.tlsEngineWrite(id, copy(b, start, len), 0, len);
                }
                left -= len;
            }
        } catch (Throwable ignored) {
        }
    }

    public static void onUnwrap(Object engine, SSLEngineResult result, ByteBuffer[] dsts, int[] positions, long tag) {
        try {
            if (result == null || result.bytesConsumed() <= 0) return;
            int id = System.identityHashCode(engine);
            int left = positions == null ? 0 : result.bytesProduced();
            if (left <= 0) {
                NativeBridge.tlsEngineRead(id, tag, null, 0, 0);
                return;
            }
            for (int i = 0; i < positions.length && left > 0; i++) {
                if (positions[i] == UNUSED) continue;
                ByteBuffer b = dsts[i];
                int start = positions[i];
                int len = Math.min(left, b.position() - start);
                if (len <= 0) continue;
                if (b.hasArray()) {
                    NativeBridge.tlsEngineRead(id, tag, b.array(), b.arrayOffset() + start, len);
                } else if (b.isDirect()) {
                    NativeBridge.tlsEngineReadDirect(id, tag, b, start, len);
                } else {
                    NativeBridge.tlsEngineRead(id, tag, copy(b, start, len), 0, len);
                }
                left -= len;
            }
        } catch (Throwable ignored) {
        }
    }

    private static byte[] copy(ByteBuffer b, int start, int len) {
        byte[] data = new byte[len];
        ByteBuffer d = b.duplicate();
        d.position(start);
        d.get(data);
        return data;
    }
}
