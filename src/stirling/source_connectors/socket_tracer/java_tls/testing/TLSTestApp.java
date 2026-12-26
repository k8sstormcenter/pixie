/*
 * Copyright 2018- The Pixie Authors.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

import java.io.ByteArrayOutputStream;
import java.io.Closeable;
import java.io.EOFException;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.channels.ServerSocketChannel;
import java.nio.channels.SocketChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.security.KeyFactory;
import java.security.KeyStore;
import java.security.PrivateKey;
import java.security.cert.Certificate;
import java.security.cert.CertificateFactory;
import java.security.spec.PKCS8EncodedKeySpec;
import java.util.Base64;
import java.util.Locale;
import javax.net.ssl.KeyManagerFactory;
import javax.net.ssl.SSLContext;
import javax.net.ssl.SSLEngine;
import javax.net.ssl.SSLEngineResult;
import javax.net.ssl.SSLSocket;
import javax.net.ssl.SSLSocketFactory;
import javax.net.ssl.TrustManagerFactory;

// An HTTPS server and client that use the TLS implementation of the JDK (JSSE) through each of
// its APIs, to test the tracing of JSSE plaintext:
//   socket:        SSLSocket, the blocking stream API.
//   engine_heap:   SSLEngine with heap buffers.
//   engine_direct: SSLEngine with direct buffers, which is what Netty uses by default.
//   plain:         no TLS, to test that the tracing leaves other connections of a JVM alone.
// The server listens on one port per API and answers every GET with a body that names the API.
// The client uses SSLSocket for all of its requests over TLS.
//
// Usage:
//   TLSTestApp serve <cert> <key> [<port> <port> <port> <port>]
//     Serves until killed. The ports are for the APIs in the order above.
//   TLSTestApp loop <cert> <key>
//     Serves, and every 200 ms sends itself two requests per API: a short one with a short
//     response, and one that takes several TLS records, as does its response. Writes that the JDK
//     rejects follow. In every other round, the SSLSocket of the client is layered over a socket
//     that is connected already. Prints "ROUND <n> ok" after each round that went as expected.
//   TLSTestApp bench <cert> <key> <warmup seconds> <measure seconds> <body bytes>
//     Serves, and for one API after the other sends itself requests back to back on a single
//     connection. Prints the number of requests that were answered in the measured time.
public class TLSTestApp {
  private static final String[] MODES = {"socket", "engine_heap", "engine_direct", "plain"};
  private static final String EMPTY_LINE = "\r\n\r\n";
  private static final String CONTENT_LENGTH = "Content-Length: ";
  // File name of the native library that the Java TLS agent loads.
  private static final String AGENT_LIB = "/libcoroot_java_tls.so";
  // Length of a write that the JDK rejects, which no request or response has.
  private static final int INVALID_WRITE_BYTES = 8;
  // What the path of a request for a long response starts with.
  private static final String LONG_PATH = "/long-";
  private static final int LONG_HEADER_BYTES = 20000;
  private static final int LONG_BODY_BYTES = 40000;

  // Reads and writes the plaintext of one TLS connection.
  private interface Connection {
    // Returns the number of bytes that were read into buf, or -1 at the end of the stream.
    int read(byte[] buf) throws IOException;

    void write(byte[] data) throws IOException;
  }

  private static final class SocketConnection implements Connection {
    private final InputStream in;
    private final OutputStream out;

    SocketConnection(Socket socket) throws IOException {
      in = socket.getInputStream();
      out = socket.getOutputStream();
    }

    @Override
    public int read(byte[] buf) throws IOException {
      return in.read(buf);
    }

    @Override
    public void write(byte[] data) throws IOException {
      out.write(data);
      out.flush();
    }
  }

  // Drives an SSLEngine over a blocking SocketChannel. Every other call spreads the plaintext over
  // several buffers.
  private static final class EngineConnection implements Connection {
    private final SocketChannel channel;
    private final SSLEngine engine;
    private final boolean direct;
    // Ciphertext from the peer that the engine has not consumed yet.
    private final ByteBuffer netIn;
    private final ByteBuffer netOut;
    // Plaintext from the peer that read() has not returned yet.
    private final ByteBuffer appIn;
    private ByteBuffer appOut;
    private boolean splitWrap;
    private boolean splitUnwrap;

    EngineConnection(SocketChannel channel, SSLEngine engine, boolean direct) throws IOException {
      this.channel = channel;
      this.engine = engine;
      this.direct = direct;
      netIn = allocate(engine.getSession().getPacketBufferSize());
      netOut = allocate(engine.getSession().getPacketBufferSize());
      appIn = allocate(engine.getSession().getApplicationBufferSize());
      appOut = allocate(0);

      engine.beginHandshake();
      boolean handshaking = true;
      while (handshaking) {
        handshaking = handshakeStep();
      }
    }

    @Override
    public int read(byte[] buf) throws IOException {
      while (appIn.position() == 0) {
        // The engine can ask for handshake steps at any time, e.g. for a TLS 1.3 session ticket.
        if (!handshakeStep() && unwrap() < 0) {
          return -1;
        }
      }
      appIn.flip();
      int n = Math.min(buf.length, appIn.remaining());
      appIn.get(buf, 0, n);
      appIn.compact();
      return n;
    }

    @Override
    public void write(byte[] data) throws IOException {
      if (appOut.capacity() < data.length) {
        appOut = allocate(data.length);
      }
      appOut.clear();
      appOut.put(data);
      appOut.flip();
      wrap(appOut);
    }

    private ByteBuffer allocate(int size) {
      return direct ? ByteBuffer.allocateDirect(size) : ByteBuffer.allocate(size);
    }

    // Does what the engine asks for to move the handshake forward. Returns false if the engine
    // asks for nothing.
    private boolean handshakeStep() throws IOException {
      switch (engine.getHandshakeStatus()) {
        case NEED_WRAP:
          wrap(ByteBuffer.allocate(0));
          return true;
        case NEED_UNWRAP:
          if (unwrap() < 0) {
            throw new EOFException("connection closed during the handshake");
          }
          return true;
        case NEED_TASK:
          Runnable task;
          while ((task = engine.getDelegatedTask()) != null) {
            task.run();
          }
          return true;
        default:
          return false;
      }
    }

    // Returns three buffers. The first is not part of buf and is to be left out of the call. The
    // second and the third are the first 16 bytes of buf and the rest.
    private ByteBuffer[] split(ByteBuffer buf, boolean readOnly) {
      ByteBuffer head = buf.duplicate();
      head.limit(Math.min(buf.position() + 16, buf.limit()));
      ByteBuffer tail = readOnly ? buf.asReadOnlyBuffer() : buf.duplicate();
      tail.position(head.limit());
      return new ByteBuffer[] {ByteBuffer.wrap(ascii("not part of the call")), head, tail};
    }

    // Encrypts src and sends the resulting records.
    private void wrap(ByteBuffer src) throws IOException {
      do {
        netOut.clear();
        SSLEngineResult result =
            splitWrap ? engine.wrap(split(src, true), 1, 2, netOut) : engine.wrap(src, netOut);
        if (splitWrap) {
          src.position(src.position() + result.bytesConsumed());
        }
        splitWrap = !splitWrap;
        if (result.getStatus() != SSLEngineResult.Status.OK) {
          throw new IOException("wrap: " + result.getStatus());
        }
        netOut.flip();
        while (netOut.hasRemaining()) {
          channel.write(netOut);
        }
      } while (src.hasRemaining());
    }

    // Decrypts one record into appIn, reading from the channel as needed. Returns the number of
    // plaintext bytes in that record, or -1 if the peer closed the connection.
    private int unwrap() throws IOException {
      while (true) {
        netIn.flip();
        SSLEngineResult result =
            splitUnwrap
                ? engine.unwrap(netIn, split(appIn, false), 1, 2)
                : engine.unwrap(netIn, appIn);
        if (splitUnwrap) {
          appIn.position(appIn.position() + result.bytesProduced());
        }
        splitUnwrap = !splitUnwrap;
        netIn.compact();
        switch (result.getStatus()) {
          case OK:
            return result.bytesProduced();
          case BUFFER_UNDERFLOW:
            if (channel.read(netIn) < 0) {
              return -1;
            }
            break;
          case CLOSED:
            return -1;
          default:
            throw new IOException("unwrap: " + result.getStatus());
        }
      }
    }
  }

  // An HTTP client with a persistent connection.
  private static final class Client implements Closeable {
    private final Socket socket;
    private final Connection connection;
    private final byte[] buf = new byte[8192];

    Client(SSLContext context, String mode, int port, boolean layered) throws IOException {
      InetAddress loopback = InetAddress.getLoopbackAddress();
      SSLSocketFactory factory = context.getSocketFactory();
      if (mode.equals("plain")) {
        socket = new Socket(loopback, port);
      } else if (layered) {
        socket = factory.createSocket(new Socket(loopback, port), "localhost", port, true);
      } else {
        socket = factory.createSocket(loopback, port);
      }
      connection = new SocketConnection(socket);
    }

    // Sends a GET for the given path and returns the body of the response.
    String get(String path) throws IOException {
      String head = "GET " + path + " HTTP/1.1\r\nHost: localhost";
      if (path.startsWith(LONG_PATH)) {
        head += "\r\nX-Filler: " + filler(LONG_HEADER_BYTES);
      }
      connection.write(ascii(head + EMPTY_LINE));

      ByteArrayOutputStream response = new ByteArrayOutputStream();
      int bodyStart = -1;
      int bodyEnd = -1;
      while (bodyStart < 0 || response.size() < bodyEnd) {
        int n = connection.read(buf);
        if (n < 0) {
          throw new EOFException("connection closed in the middle of a response");
        }
        response.write(buf, 0, n);
        if (bodyStart < 0) {
          String text = response.toString("US-ASCII");
          int headEnd = text.indexOf(EMPTY_LINE);
          if (headEnd >= 0) {
            int value = text.indexOf(CONTENT_LENGTH) + CONTENT_LENGTH.length();
            int length = Integer.parseInt(text.substring(value, text.indexOf('\r', value)));
            bodyStart = headEnd + EMPTY_LINE.length();
            bodyEnd = bodyStart + length;
          }
        }
      }
      return response.toString("US-ASCII").substring(bodyStart);
    }

    // Closes the connection. Tries writes that the JDK's TLS implementation rejects with an
    // exception, before and after that, and throws if it does not reject them.
    void closeWithInvalidWrites() throws IOException {
      if (!(socket instanceof SSLSocket)) {
        close();
        return;
      }
      OutputStream out = socket.getOutputStream();
      try {
        out.write(null, 0, 0);
        throw new IOException("the write of a null array did not throw");
      } catch (NullPointerException expected) {
        // What the JDK throws for a null array.
      }
      try {
        out.write(new byte[INVALID_WRITE_BYTES / 2], 0, INVALID_WRITE_BYTES);
        throw new IOException("the write of a range outside of the array did not throw");
      } catch (IndexOutOfBoundsException expected) {
        // What the JDK throws for a range outside of the array.
      }
      close();
      boolean written = false;
      try {
        out.write(new byte[INVALID_WRITE_BYTES]);
        written = true;
      } catch (IOException expected) {
        // What the JDK throws when the socket is closed.
      }
      if (written) {
        throw new IOException("the write to a closed socket did not throw");
      }
    }

    @Override
    public void close() throws IOException {
      socket.close();
    }
  }

  private interface Task {
    void run() throws Exception;
  }

  private static void spawn(final Task task) {
    Thread thread =
        new Thread(
            () -> {
              try {
                task.run();
              } catch (Exception e) {
                e.printStackTrace();
              }
            });
    thread.setDaemon(true);
    thread.start();
  }

  private static byte[] ascii(String text) {
    return text.getBytes(StandardCharsets.US_ASCII);
  }

  // Returns text of the given length that does not repeat itself: "0,1,2,3,...".
  private static String filler(int length) {
    StringBuilder text = new StringBuilder();
    for (int i = 0; text.length() < length; i++) {
      text.append(i).append(',');
    }
    text.setLength(length);
    return text.toString();
  }

  private static String body(String mode, int bodyBytes) {
    String body = "served-by=" + mode;
    return body + filler(Math.max(0, bodyBytes - body.length()));
  }

  private static byte[] response(String mode, int bodyBytes) {
    String body = body(mode, bodyBytes);
    String head = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n";
    return ascii(head + CONTENT_LENGTH + body.length() + EMPTY_LINE + body);
  }

  // Answers the requests on one connection until the client closes it.
  private static void serve(Connection connection, String mode, int bodyBytes) throws IOException {
    byte[] response = response(mode, bodyBytes);
    byte[] longResponse = response(mode, LONG_BODY_BYTES);
    byte[] buf = new byte[4096];
    StringBuilder request = new StringBuilder();
    int n;
    while ((n = connection.read(buf)) > 0) {
      request.append(new String(buf, 0, n, StandardCharsets.US_ASCII));
      // The client sends one GET at a time and no body, so an empty line ends a request.
      if (request.length() >= EMPTY_LINE.length()
          && request.lastIndexOf(EMPTY_LINE) == request.length() - EMPTY_LINE.length()) {
        boolean isLong = request.indexOf("GET " + LONG_PATH) == 0;
        connection.write(isLong ? longResponse : response);
        request.setLength(0);
      }
    }
  }

  // Starts one server per mode on the given ports, where 0 stands for any free port. Returns the
  // ports that the servers listen on.
  private static int[] startServers(final SSLContext context, int[] ports, final int bodyBytes)
      throws IOException {
    int[] bound = new int[MODES.length];
    for (int i = 0; i < MODES.length; i++) {
      final String mode = MODES[i];
      if (mode.equals("socket") || mode.equals("plain")) {
        final ServerSocket server =
            mode.equals("socket")
                ? context.getServerSocketFactory().createServerSocket(ports[i])
                : new ServerSocket(ports[i]);
        bound[i] = server.getLocalPort();
        spawn(
            () -> {
              while (true) {
                final Socket socket = server.accept();
                spawn(
                    () -> {
                      try (Socket s = socket) {
                        serve(new SocketConnection(s), mode, bodyBytes);
                      }
                    });
              }
            });
      } else {
        final boolean direct = mode.equals("engine_direct");
        final ServerSocketChannel server = ServerSocketChannel.open();
        server.socket().bind(new InetSocketAddress(ports[i]));
        bound[i] = server.socket().getLocalPort();
        spawn(
            () -> {
              while (true) {
                final SocketChannel channel = server.accept();
                spawn(
                    () -> {
                      try (SocketChannel c = channel) {
                        SSLEngine engine = context.createSSLEngine();
                        engine.setUseClientMode(false);
                        serve(new EngineConnection(c, engine, direct), mode, bodyBytes);
                      }
                    });
              }
            });
      }
    }
    return bound;
  }

  private static void loop(SSLContext context, int[] ports) throws InterruptedException {
    for (int round = 1; ; round++) {
      boolean layered = round % 2 == 0;
      String query = layered ? "?layered" : "";
      try {
        for (int i = 0; i < MODES.length; i++) {
          String body = body(MODES[i], 0);
          String longBody = body(MODES[i], LONG_BODY_BYTES);
          try (Client client = new Client(context, MODES[i], ports[i], layered)) {
            if (!client.get("/" + MODES[i] + query).equals(body)
                || !client.get(LONG_PATH + MODES[i] + query).equals(longBody)) {
              throw new IOException("unexpected response from " + MODES[i]);
            }
            client.closeWithInvalidWrites();
          }
        }
        System.out.println("ROUND " + round + " ok");
      } catch (IOException e) {
        System.out.println("ROUND " + round + " FAILED: " + e);
      }
      Thread.sleep(200);
    }
  }

  // Sends requests back to back for the given time and returns how many were answered.
  private static long run(Client client, String path, String body, long seconds)
      throws IOException {
    long requests = 0;
    long end = System.nanoTime() + seconds * 1000000000L;
    while (System.nanoTime() < end) {
      if (!client.get(path).equals(body)) {
        throw new IOException("unexpected response to " + path);
      }
      requests++;
    }
    return requests;
  }

  private static void bench(
      SSLContext context, int[] ports, long warmupSeconds, long measureSeconds, int bodyBytes)
      throws IOException {
    // Whether the agent is active, i.e. whether its native library is mapped into this process.
    boolean agent = false;
    for (String line : Files.readAllLines(Paths.get("/proc/self/maps"))) {
      agent |= line.endsWith(AGENT_LIB);
    }

    for (int i = 0; i < MODES.length; i++) {
      String path = "/" + MODES[i];
      String body = body(MODES[i], bodyBytes);
      try (Client client = new Client(context, MODES[i], ports[i], false)) {
        run(client, path, body, warmupSeconds);
        long start = System.nanoTime();
        long requests = run(client, path, body, measureSeconds);
        double seconds = (System.nanoTime() - start) / 1e9;
        System.out.println(
            String.format(
                Locale.ROOT,
                "BENCH mode=%s agent=%b body_bytes=%d requests=%d seconds=%.3f",
                MODES[i],
                agent,
                body.length(),
                requests,
                seconds));
      }
    }
  }

  // Returns a context that serves with the given certificate and key, both PEM files, and that
  // trusts the servers which present that certificate.
  private static SSLContext context(String certPath, String keyPath) throws Exception {
    Certificate cert;
    try (InputStream in = new FileInputStream(certPath)) {
      cert = CertificateFactory.getInstance("X.509").generateCertificate(in);
    }
    String pem = new String(Files.readAllBytes(Paths.get(keyPath)), StandardCharsets.US_ASCII);
    byte[] der = Base64.getDecoder().decode(pem.replaceAll("-----[A-Z ]+-----|\\s", ""));
    PrivateKey key = KeyFactory.getInstance("RSA").generatePrivate(new PKCS8EncodedKeySpec(der));

    char[] password = "password".toCharArray();
    KeyStore store = KeyStore.getInstance(KeyStore.getDefaultType());
    store.load(null, null);
    store.setKeyEntry("server", key, password, new Certificate[] {cert});
    store.setCertificateEntry("trusted", cert);

    KeyManagerFactory keys = KeyManagerFactory.getInstance(KeyManagerFactory.getDefaultAlgorithm());
    keys.init(store, password);
    TrustManagerFactory trust =
        TrustManagerFactory.getInstance(TrustManagerFactory.getDefaultAlgorithm());
    trust.init(store);

    SSLContext context = SSLContext.getInstance("TLS");
    context.init(keys.getKeyManagers(), trust.getTrustManagers(), null);
    return context;
  }

  public static void main(String[] args) throws Exception {
    String command = args.length >= 3 ? args[0] : "";
    boolean hasPorts = args.length == 3 + MODES.length;
    boolean serve = command.equals("serve") && (args.length == 3 || hasPorts);
    boolean loop = command.equals("loop") && args.length == 3;
    boolean bench = command.equals("bench") && args.length == 6;
    if (!serve && !loop && !bench) {
      System.err.println("usage: TLSTestApp serve|loop|bench <cert> <key> ...");
      System.exit(2);
    }

    int[] ports = new int[MODES.length];
    for (int i = 0; serve && hasPorts && i < MODES.length; i++) {
      ports[i] = Integer.parseInt(args[3 + i]);
    }
    int bodyBytes = bench ? Integer.parseInt(args[5]) : 0;

    SSLContext context = context(args[1], args[2]);
    ports = startServers(context, ports, bodyBytes);
    StringBuilder ready = new StringBuilder("READY");
    for (int i = 0; i < MODES.length; i++) {
      ready.append(' ').append(MODES[i]).append('=').append(ports[i]);
    }
    System.out.println(ready);

    if (serve) {
      Thread.currentThread().join();
    } else if (loop) {
      loop(context, ports);
    } else {
      bench(context, ports, Long.parseLong(args[3]), Long.parseLong(args[4]), bodyBytes);
    }
  }
}
