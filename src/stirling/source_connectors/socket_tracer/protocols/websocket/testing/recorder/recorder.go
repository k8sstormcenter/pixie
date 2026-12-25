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

// The recorder has the client and the server of a WebSocket library talk to each other, and writes
// down each byte that they write to their connection and each message that they send. A test then
// compares what the tracer makes of the bytes with the messages.
//
// The output has one record per line, with fields that are separated by spaces. Fields that can
// hold any byte are in hexadecimal digits:
//
//	write <side> <bytes>
//	open <path> <subprotocol> <extensions>
//	message <side> <opcode> <compressed> <payload>
//	stream <headers>
//	exchange <sent by the client> <sent by the server>
//	end
package main

import (
	"encoding/hex"
	"errors"
	"flag"
	"fmt"
	"io"
	"log"
	"math/rand"
	"net"
	"net/http"
	"os"
	"sort"
	"strings"
	"sync"
	"time"

	"github.com/gorilla/websocket"
	"github.com/moby/spdystream"

	"px.dev/pixie/src/stirling/testing/demo_apps/go_websocket/tunnel"
)

const (
	clientSide = "client"
	serverSide = "server"

	tunnelSubprotocol = "SPDY/3.1+portforward.k8s.io"
)

// recorder keeps the lines of the output for one session.
type recorder struct {
	mu    sync.Mutex
	lines []string
	ended bool
}

// line adds a line, unless the session has ended.
func (r *recorder) line(fields ...string) {
	r.mu.Lock()
	defer r.mu.Unlock()
	if !r.ended {
		r.lines = append(r.lines, strings.Join(fields, " ")+"\n")
	}
}

// end ends the session and returns its lines. The libraries can still write after that: the end
// of a stream takes several writes, of which the last one is empty, and the other side has read
// the end before that one.
func (r *recorder) end() string {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.ended = true
	return strings.Join(r.lines, "") + "end\n"
}

func encode(s string) string {
	return hex.EncodeToString([]byte(s))
}

// recordedConn is one end of a connection. What is written to it is recorded before the other end
// can read it, so that an answer never comes before what it answers.
type recordedConn struct {
	net.Conn
	side string
	r    *recorder
}

func (c *recordedConn) Write(p []byte) (int, error) {
	c.r.line("write", c.side, hex.EncodeToString(p))
	return c.Conn.Write(p)
}

// oneConnListener accepts one connection.
type oneConnListener struct {
	conns chan net.Conn
	addr  net.Addr
}

func newOneConnListener(conn net.Conn) *oneConnListener {
	l := &oneConnListener{conns: make(chan net.Conn, 1), addr: conn.LocalAddr()}
	l.conns <- conn
	close(l.conns)
	return l
}

func (l *oneConnListener) Accept() (net.Conn, error) {
	conn, ok := <-l.conns
	if !ok {
		return nil, net.ErrClosed
	}
	return conn, nil
}

func (l *oneConnListener) Close() error   { return nil }
func (l *oneConnListener) Addr() net.Addr { return l.addr }

// connect opens a WebSocket connection, and returns its client and its server.
func connect(r *recorder, rng *rand.Rand, path, subprotocol string, compress bool) (*websocket.Conn, *websocket.Conn) {
	// A message that does not fit in the buffer is sent in several frames.
	bufferSizes := []int{0, 64, 500, 4096, 40000}
	clientEnd, serverEnd := net.Pipe()

	upgrader := websocket.Upgrader{
		EnableCompression: compress,
		WriteBufferSize:   bufferSizes[rng.Intn(len(bufferSizes))],
	}
	dialer := websocket.Dialer{
		EnableCompression: compress,
		WriteBufferSize:   bufferSizes[rng.Intn(len(bufferSizes))],
		NetDial: func(string, string) (net.Conn, error) {
			return &recordedConn{Conn: clientEnd, side: clientSide, r: r}, nil
		},
	}
	if subprotocol != "" {
		upgrader.Subprotocols = []string{subprotocol}
		dialer.Subprotocols = []string{"another", subprotocol}
	}

	accepted := make(chan *websocket.Conn, 1)
	httpServer := &http.Server{
		ReadHeaderTimeout: time.Minute,
		Handler: http.HandlerFunc(func(w http.ResponseWriter, req *http.Request) {
			ws, err := upgrader.Upgrade(w, req, nil)
			if err != nil {
				log.Fatalf("upgrade: %v", err)
			}
			accepted <- ws
		}),
	}
	listener := newOneConnListener(&recordedConn{Conn: serverEnd, side: serverSide, r: r})
	go func() {
		if err := httpServer.Serve(listener); !errors.Is(err, net.ErrClosed) {
			log.Fatalf("serve: %v", err)
		}
	}()

	client, resp, err := dialer.Dial("ws://example.com"+path, nil)
	if err != nil {
		log.Fatalf("dial: %v", err)
	}
	server := <-accepted
	r.line("open", encode(path), encode(client.Subprotocol()),
		encode(resp.Header.Get("Sec-Websocket-Extensions")))
	return client, server
}

// drain reads messages until the other side closes the connection, and answers nothing by itself.
func drain(ws *websocket.Conn) {
	ws.SetPingHandler(func(string) error { return nil })
	ws.SetCloseHandler(func(int, string) error { return nil })
	go func() {
		for {
			if _, _, err := ws.NextReader(); err != nil {
				return
			}
		}
	}()
}

func randomBytes(rng *rand.Rand, size int) []byte {
	b := make([]byte, size)
	rng.Read(b)
	return b
}

func randomText(rng *rand.Rand, size int) []byte {
	words := []string{"pod", "node", "status", "running", "error", "watch", "event", "name"}
	var text []byte
	for len(text) < size {
		text = append(text, words[rng.Intn(len(words))]...)
		text = append(text, ' ')
	}
	return text[:size]
}

func randomSize(rng *rand.Rand) int {
	switch rng.Intn(8) {
	case 0:
		// Sizes around the ones where the length of a frame takes more bytes.
		sizes := []int{0, 1, 125, 126, 127, 65535, 65536, 65537}
		return sizes[rng.Intn(len(sizes))]
	case 1:
		return rng.Intn(100000)
	default:
		return rng.Intn(2000)
	}
}

// sender sends the messages of one side.
type sender struct {
	ws       *websocket.Conn
	side     string
	compress bool
	rng      *rand.Rand
	r        *recorder
}

func (s *sender) record(messageType int, compressed bool, payload []byte) {
	flag := "0"
	if compressed {
		flag = "1"
	}
	s.r.line("message", s.side, fmt.Sprint(messageType), flag, hex.EncodeToString(payload))
}

func (s *sender) control(messageType int, payload []byte) {
	if err := s.ws.WriteControl(messageType, payload, time.Time{}); err != nil {
		log.Fatalf("control: %v", err)
	}
	s.record(messageType, false, payload)
}

func (s *sender) pingOrPong() {
	messageType := websocket.PingMessage
	if s.rng.Intn(2) == 0 {
		messageType = websocket.PongMessage
	}
	s.control(messageType, randomBytes(s.rng, s.rng.Intn(126)))
}

// inParts sends a message as the application makes it, with control frames between the parts.
func (s *sender) inParts(messageType int, payload []byte) {
	w, err := s.ws.NextWriter(messageType)
	if err != nil {
		log.Fatalf("next writer: %v", err)
	}
	for rest := payload; len(rest) > 0; {
		n := 1 + s.rng.Intn(len(rest))
		if _, err := w.Write(rest[:n]); err != nil {
			log.Fatalf("write: %v", err)
		}
		rest = rest[n:]
		if s.rng.Intn(3) == 0 {
			s.pingOrPong()
		}
	}
	if err := w.Close(); err != nil {
		log.Fatalf("close writer: %v", err)
	}
}

func (s *sender) data() {
	messageType := websocket.TextMessage
	size := randomSize(s.rng)
	payload := randomText(s.rng, size)
	if s.rng.Intn(2) == 0 {
		messageType = websocket.BinaryMessage
		payload = randomBytes(s.rng, size)
	}
	compressed := s.compress && s.rng.Intn(3) != 0
	s.ws.EnableWriteCompression(compressed)
	if s.compress {
		// The levels go from -2 to 9.
		if err := s.ws.SetCompressionLevel(s.rng.Intn(12) - 2); err != nil {
			log.Fatalf("level: %v", err)
		}
	}

	switch s.rng.Intn(4) {
	case 0:
		s.inParts(messageType, payload)
	case 1:
		prepared, err := websocket.NewPreparedMessage(messageType, payload)
		if err != nil {
			log.Fatalf("prepare: %v", err)
		}
		if err := s.ws.WritePreparedMessage(prepared); err != nil {
			log.Fatalf("write prepared: %v", err)
		}
	default:
		if err := s.ws.WriteMessage(messageType, payload); err != nil {
			log.Fatalf("write message: %v", err)
		}
	}
	s.record(messageType, compressed, payload)
}

// recordMessages records a connection on which both sides send messages of all kinds.
func recordMessages(r *recorder, rng *rand.Rand, session int) {
	compress := rng.Intn(3) != 0
	subprotocol := ""
	if rng.Intn(2) == 0 {
		subprotocol = "chat.example.com"
	}
	client, server := connect(r, rng, fmt.Sprintf("/socket?session=%d", session), subprotocol, compress)
	drain(client)
	drain(server)

	senders := []*sender{
		{ws: client, side: clientSide, compress: compress, rng: rng, r: r},
		{ws: server, side: serverSide, compress: compress, rng: rng, r: r},
	}
	for n := 5 + rng.Intn(25); n > 0; n-- {
		s := senders[rng.Intn(len(senders))]
		if rng.Intn(6) == 0 {
			s.pingOrPong()
		} else {
			s.data()
		}
	}
	goodbye := websocket.FormatCloseMessage(websocket.CloseNormalClosure, "goodbye")
	for _, s := range senders {
		s.control(websocket.CloseMessage, goodbye)
	}
	client.Close()
	server.Close()
}

// headerLines returns the headers of a stream in the order of their names, which are sent in lower
// case.
func headerLines(headers http.Header) string {
	var lines []string
	for name, values := range headers {
		lines = append(lines, strings.ToLower(name)+": "+values[0])
	}
	sort.Strings(lines)
	return strings.Join(lines, "\n")
}

// recordTunnel records a connection that carries a SPDY connection, the way Kubernetes forwards
// ports. The server sends back what it gets on a stream.
func recordTunnel(r *recorder, rng *rand.Rand, session int) {
	client, server := connect(r, rng, fmt.Sprintf("/forward?session=%d", session), tunnelSubprotocol, false)
	serverConn, err := spdystream.NewConnection(tunnel.NewConn(server), true)
	if err != nil {
		log.Fatalf("server: %v", err)
	}
	clientConn, err := spdystream.NewConnection(tunnel.NewConn(client), false)
	if err != nil {
		log.Fatalf("client: %v", err)
	}
	go serverConn.Serve(spdystream.MirrorStreamHandler)
	go clientConn.Serve(spdystream.NoOpStreamHandler)

	var streams []*spdystream.Stream
	for n := 1 + rng.Intn(5); n > 0; n-- {
		headers := http.Header{}
		headers.Set("streamtype", "data")
		headers.Set("port", fmt.Sprint(1+rng.Intn(65535)))
		headers.Set("requestid", fmt.Sprint(len(streams)))
		stream, err := clientConn.CreateStream(headers, nil, false)
		if err != nil {
			log.Fatalf("create stream: %v", err)
		}
		if err := stream.WaitTimeout(time.Minute); err != nil {
			log.Fatalf("wait for the reply: %v", err)
		}
		r.line("stream", encode(headerLines(headers)))
		streams = append(streams, stream)
	}
	for n := 5 + rng.Intn(20); n > 0; n-- {
		if rng.Intn(5) == 0 {
			if _, err := clientConn.Ping(); err != nil {
				log.Fatalf("ping: %v", err)
			}
		}
		stream := streams[rng.Intn(len(streams))]
		sent := randomBytes(rng, 1+rng.Intn(5000))
		if _, err := stream.Write(sent); err != nil {
			log.Fatalf("write to stream: %v", err)
		}
		received := make([]byte, len(sent))
		if _, err := io.ReadFull(stream, received); err != nil {
			log.Fatalf("read from stream: %v", err)
		}
		r.line("exchange", hex.EncodeToString(sent), hex.EncodeToString(received))
	}
	for _, stream := range streams {
		if err := stream.Close(); err != nil {
			log.Fatalf("close stream: %v", err)
		}
		// The server ends its part of the stream after the client did.
		if rest, err := io.ReadAll(stream); err != nil || len(rest) != 0 {
			log.Fatalf("read the end of a stream: %d bytes, %v", len(rest), err)
		}
	}
}

func main() {
	seed := flag.Int64("seed", 1, "Seed of the sessions.")
	sessions := flag.Int("sessions", 1, "Number of sessions.")
	useTunnel := flag.Bool("tunnel", false, "Record sessions that carry a SPDY connection.")
	output := flag.String("output", "", "File to write to.")
	flag.Parse()

	file, err := os.Create(*output)
	if err != nil {
		log.Fatal(err)
	}
	for i := 0; i < *sessions; i++ {
		// A recorder of its own keeps a session free of what the one before it still writes.
		r := &recorder{}
		rng := rand.New(rand.NewSource(*seed + int64(i)))
		if *useTunnel {
			recordTunnel(r, rng, i)
		} else {
			recordMessages(r, rng, i)
		}
		if _, err := file.WriteString(r.end()); err != nil {
			log.Fatal(err)
		}
	}
	if err := file.Close(); err != nil {
		log.Fatal(err)
	}
}
