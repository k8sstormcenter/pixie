#include <jni.h>

// The plaintext of one TLS record. More than that is handed off in several pieces.
#define MAX_PAYLOAD_SIZE 16384

static __thread char tls_buf[MAX_PAYLOAD_SIZE];

int coroot_java_tls_write_exit(const char *buf, int len, int fd) {
    asm volatile("" ::: "memory");
    return len;
}

int coroot_java_tls_read_exit(const char *buf, int len, int fd) {
    asm volatile("" ::: "memory");
    return len;
}

struct engine_io {
    unsigned long long engine;
    unsigned long long record_tag;
    const char *buf;
    long long size;
};

int coroot_java_tls_engine_write(const struct engine_io *io) {
    asm volatile("" ::: "memory");
    return 0;
}

int coroot_java_tls_engine_read(const struct engine_io *io) {
    asm volatile("" ::: "memory");
    return 0;
}

// Copies up to MAX_PAYLOAD_SIZE bytes of an array to tls_buf. Returns how many, or -1.
static jint copy_to_tls_buf(JNIEnv *env, jbyteArray data, jint offset, jint length) {
    jint n = length < MAX_PAYLOAD_SIZE ? length : MAX_PAYLOAD_SIZE;
    (*env)->GetByteArrayRegion(env, data, offset, n, (jbyte *)tls_buf);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return -1;
    }
    return n;
}

static const char *direct_address(JNIEnv *env, jobject buffer, jint offset) {
    const char *addr = (const char *)(*env)->GetDirectBufferAddress(env, buffer);
    return addr ? addr + offset : 0;
}

// What leads from an SSLSocket to the file descriptor of its connection.
struct socket_ids {
    int state; // 0: not looked up yet, 1: usable, -1: this JDK does not have one of them
    jclass ssl_socket;
    jfieldID self;
    jfieldID impl;
    jmethodID get_file_descriptor;
    jfieldID fd;
};

static struct socket_ids socket_ids;

static int find_socket_ids(JNIEnv *env, struct socket_ids *ids) {
    jclass ssl_socket = (*env)->FindClass(env, "sun/security/ssl/BaseSSLSocketImpl");
    if (!ssl_socket) return 0;
    jclass socket = (*env)->FindClass(env, "java/net/Socket");
    if (!socket) return 0;
    jclass impl = (*env)->FindClass(env, "java/net/SocketImpl");
    if (!impl) return 0;
    jclass descriptor = (*env)->FindClass(env, "java/io/FileDescriptor");
    if (!descriptor) return 0;

    ids->self = (*env)->GetFieldID(env, ssl_socket, "self", "Ljava/net/Socket;");
    if (!ids->self) return 0;
    ids->impl = (*env)->GetFieldID(env, socket, "impl", "Ljava/net/SocketImpl;");
    if (!ids->impl) return 0;
    ids->get_file_descriptor =
        (*env)->GetMethodID(env, impl, "getFileDescriptor", "()Ljava/io/FileDescriptor;");
    if (!ids->get_file_descriptor) return 0;
    ids->fd = (*env)->GetFieldID(env, descriptor, "fd", "I");
    if (!ids->fd) return 0;
    ids->ssl_socket = (*env)->NewGlobalRef(env, ssl_socket);
    return ids->ssl_socket != 0;
}

// Several threads can get here at the same time. They look up the same values.
static const struct socket_ids *get_socket_ids(JNIEnv *env) {
    int state = __atomic_load_n(&socket_ids.state, __ATOMIC_ACQUIRE);
    if (state == 0) {
        struct socket_ids ids = {0};
        state = find_socket_ids(env, &ids) ? 1 : -1;
        if (state < 0) {
            (*env)->ExceptionClear(env);
        } else {
            socket_ids.ssl_socket = ids.ssl_socket;
            socket_ids.self = ids.self;
            socket_ids.impl = ids.impl;
            socket_ids.get_file_descriptor = ids.get_file_descriptor;
            socket_ids.fd = ids.fd;
        }
        __atomic_store_n(&socket_ids.state, state, __ATOMIC_RELEASE);
    }
    return state > 0 ? &socket_ids : 0;
}

// Returns the file descriptor that an SSLSocket reads and writes, or -1 if there is none.
static int socket_fd(JNIEnv *env, jobject ssl_socket) {
    const struct socket_ids *ids = get_socket_ids(env);
    if (!ids || !ssl_socket) {
        return -1;
    }
    // An SSLSocket is connected itself, or it is layered over a socket that is.
    jobject socket = (*env)->GetObjectField(env, ssl_socket, ids->self);
    if (!socket) {
        return -1;
    }
    if (!(*env)->IsSameObject(env, socket, ssl_socket) && (*env)->IsInstanceOf(env, socket, ids->ssl_socket)) {
        // TLS inside of TLS: the plaintext on this file descriptor is that of the outer socket.
        return -1;
    }
    jobject impl = (*env)->GetObjectField(env, socket, ids->impl);
    if (!impl) {
        return -1;
    }
    jobject descriptor = (*env)->CallObjectMethod(env, impl, ids->get_file_descriptor);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return -1;
    }
    return descriptor ? (*env)->GetIntField(env, descriptor, ids->fd) : -1;
}

JNIEXPORT void JNICALL Java_io_coroot_agent_NativeBridge_tlsWriteExit(
    JNIEnv *env, jclass cls, jobject socket, jbyteArray data, jint offset, jint length)
{
    int fd = length > 0 ? socket_fd(env, socket) : -1;
    if (fd < 0) {
        return;
    }
    while (length > 0) {
        jint n = copy_to_tls_buf(env, data, offset, length);
        if (n < 0) {
            return;
        }
        coroot_java_tls_write_exit(tls_buf, n, fd);
        offset += n;
        length -= n;
    }
}

JNIEXPORT void JNICALL Java_io_coroot_agent_NativeBridge_tlsReadExit(
    JNIEnv *env, jclass cls, jobject socket, jbyteArray data, jint offset, jint length)
{
    int fd = length > 0 ? socket_fd(env, socket) : -1;
    if (fd < 0) {
        return;
    }
    while (length > 0) {
        jint n = copy_to_tls_buf(env, data, offset, length);
        if (n < 0) {
            return;
        }
        coroot_java_tls_read_exit(tls_buf, n, fd);
        offset += n;
        length -= n;
    }
}

JNIEXPORT void JNICALL Java_io_coroot_agent_NativeBridge_tlsEngineWrite(
    JNIEnv *env, jclass cls, jint engine, jbyteArray data, jint offset, jint length)
{
    struct engine_io io = {.engine = (unsigned int)engine, .buf = tls_buf};
    while (length > 0) {
        jint n = copy_to_tls_buf(env, data, offset, length);
        if (n < 0) {
            return;
        }
        io.size = n;
        coroot_java_tls_engine_write(&io);
        offset += n;
        length -= n;
    }
}

JNIEXPORT void JNICALL Java_io_coroot_agent_NativeBridge_tlsEngineWriteDirect(
    JNIEnv *env, jclass cls, jint engine, jobject data, jint offset, jint length)
{
    struct engine_io io = {.engine = (unsigned int)engine, .size = length};
    io.buf = direct_address(env, data, offset);
    if (io.buf) {
        coroot_java_tls_engine_write(&io);
    }
}

JNIEXPORT void JNICALL Java_io_coroot_agent_NativeBridge_tlsEngineRead(
    JNIEnv *env, jclass cls, jint engine, jlong tag, jbyteArray data, jint offset, jint length)
{
    struct engine_io io = {.engine = (unsigned int)engine, .record_tag = tag, .buf = tls_buf};
    if (length <= 0) {
        // The record had no plaintext, but its tag tells which connection the engine is on.
        coroot_java_tls_engine_read(&io);
        return;
    }
    while (length > 0) {
        jint n = copy_to_tls_buf(env, data, offset, length);
        if (n < 0) {
            return;
        }
        io.size = n;
        coroot_java_tls_engine_read(&io);
        offset += n;
        length -= n;
    }
}

JNIEXPORT void JNICALL Java_io_coroot_agent_NativeBridge_tlsEngineReadDirect(
    JNIEnv *env, jclass cls, jint engine, jlong tag, jobject data, jint offset, jint length)
{
    struct engine_io io = {.engine = (unsigned int)engine, .record_tag = tag, .size = length};
    io.buf = direct_address(env, data, offset);
    if (io.buf) {
        coroot_java_tls_engine_read(&io);
    }
}
