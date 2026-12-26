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

package main

import (
	"archive/tar"
	"bytes"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"

	gorilla "github.com/gorilla/websocket"
	"github.com/moby/spdystream"
	"golang.org/x/net/websocket"

	"px.dev/pixie/src/stirling/testing/demo_apps/go_websocket/tunnel"
)

const (
	echoSubprotocol   = "echo.pixie"
	callSubprotocol   = "call.pixie"
	tunnelSubprotocol = "SPDY/3.1+portforward.k8s.io"
	pushSubprotocol   = "push.pixie"
	execSubprotocol   = "v5.channel.k8s.io"

	// More bytes than what a kernel program captures of some writes.
	longSize = 200000
)

// The channels of a command that Kubernetes runs in a container.
const (
	stdoutChannel = 1
	statusChannel = 3
)

type request struct {
	ID     int    `json:"id"`
	Method string `json:"method"`
}

type response struct {
	ID     int    `json:"id"`
	Result string `json:"result"`
}

func echo(ws *websocket.Conn) {
	if _, err := io.Copy(ws, ws); err != nil {
		log.Printf("echo: %v", err)
	}
}

func upgrade(w http.ResponseWriter, r *http.Request, subprotocol string, compress bool) *gorilla.Conn {
	upgrader := gorilla.Upgrader{
		Subprotocols:      []string{subprotocol},
		EnableCompression: compress,
		CheckOrigin:       func(*http.Request) bool { return true },
	}
	ws, err := upgrader.Upgrade(w, r, nil)
	if err != nil {
		log.Printf("upgrade: %v", err)
		return nil
	}
	return ws
}

// echoCompressed echoes messages that are compressed with permessage-deflate.
func echoCompressed(w http.ResponseWriter, r *http.Request) {
	ws := upgrade(w, r, echoSubprotocol, true)
	if ws == nil {
		return
	}
	defer ws.Close()
	for {
		messageType, data, err := ws.ReadMessage()
		if err != nil {
			return
		}
		if err := ws.WriteMessage(messageType, data); err != nil {
			return
		}
	}
}

// answerCalls answers each request with a response that carries the id of the request.
func answerCalls(w http.ResponseWriter, r *http.Request) {
	ws := upgrade(w, r, callSubprotocol, false)
	if ws == nil {
		return
	}
	defer ws.Close()
	for {
		_, data, err := ws.ReadMessage()
		if err != nil {
			return
		}
		var req request
		if err := json.Unmarshal(data, &req); err != nil {
			log.Printf("call: %v", err)
			return
		}
		reply, err := json.Marshal(response{ID: req.ID, Result: req.Method + " done"})
		if err != nil {
			log.Printf("call: %v", err)
			return
		}
		if err := ws.WriteMessage(gorilla.TextMessage, reply); err != nil {
			return
		}
	}
}

// mirrorStreams serves a SPDY connection inside the messages, and echoes what its streams carry.
func mirrorStreams(w http.ResponseWriter, r *http.Request) {
	ws := upgrade(w, r, tunnelSubprotocol, false)
	if ws == nil {
		return
	}
	conn, err := spdystream.NewConnection(tunnel.NewConn(ws), true)
	if err != nil {
		log.Printf("tunnel: %v", err)
		ws.Close()
		return
	}
	conn.Serve(spdystream.MirrorStreamHandler)
}

// push sends messages as soon as the connection is open. Of one of them, not all is
// captured by each kernel.
func push(w http.ResponseWriter, r *http.Request) {
	ws := upgrade(w, r, pushSubprotocol, false)
	if ws == nil {
		return
	}
	defer ws.Close()
	long := bytes.Repeat([]byte("long-"), longSize/len("long-"))
	for _, data := range [][]byte{[]byte("pushed-first"), long, []byte("pushed-last")} {
		if err := ws.WriteMessage(gorilla.TextMessage, data); err != nil {
			log.Printf("push: %v", err)
			return
		}
	}
	// The client closes the connection once it read the messages.
	if _, _, err := ws.ReadMessage(); err == nil {
		log.Print("push: the client sent a message")
	}
}

// makeArchive returns an archive of a long file and of a short one after it.
func makeArchive() ([]byte, error) {
	files := []struct {
		name    string
		content []byte
	}{
		{"long.txt", bytes.Repeat([]byte("0123456789"), longSize/10)},
		{"short.txt", []byte("short")},
	}
	var archive bytes.Buffer
	writer := tar.NewWriter(&archive)
	for _, file := range files {
		header := &tar.Header{Name: file.name, Mode: 0o640, Size: int64(len(file.content))}
		if err := writer.WriteHeader(header); err != nil {
			return nil, err
		}
		if _, err := writer.Write(file.content); err != nil {
			return nil, err
		}
	}
	if err := writer.Close(); err != nil {
		return nil, err
	}
	return archive.Bytes(), nil
}

// copyFiles sends an archive the way a command that Kubernetes runs in a container does. The second
// message holds most of the long file, of which not all is captured by each kernel.
func copyFiles(w http.ResponseWriter, r *http.Request) {
	ws := upgrade(w, r, execSubprotocol, false)
	if ws == nil {
		return
	}
	defer ws.Close()
	archive, err := makeArchive()
	if err != nil {
		log.Printf("copy: %v", err)
		return
	}
	const firstCut = 1000
	const secondCut = longSize
	messages := [][]byte{
		append([]byte{stdoutChannel}, archive[:firstCut]...),
		append([]byte{stdoutChannel}, archive[firstCut:secondCut]...),
		append([]byte{stdoutChannel}, archive[secondCut:]...),
		append([]byte{statusChannel}, `{"metadata":{},"status":"Success"}`...),
	}
	for _, data := range messages {
		if err := ws.WriteMessage(gorilla.BinaryMessage, data); err != nil {
			log.Printf("copy: %v", err)
			return
		}
	}
	// The client closes the connection once it read the messages.
	if _, _, err := ws.ReadMessage(); err == nil {
		log.Print("copy: the client sent a message")
	}
}

func main() {
	wsPort := flag.Int("ws_port", 50200, "Port of the plaintext WebSocket listener.")
	wssPort := flag.Int("wss_port", 50201, "Port of the TLS WebSocket listener.")
	certPath := flag.String("cert", "", "Path to the .crt file.")
	keyPath := flag.String("key", "", "Path to the .key file.")
	flag.Parse()

	http.Handle("/echo", websocket.Handler(echo))
	http.HandleFunc("/deflate", echoCompressed)
	http.HandleFunc("/call", answerCalls)
	http.HandleFunc("/tunnel", mirrorStreams)
	http.HandleFunc("/push", push)
	http.HandleFunc("/exec", copyFiles)

	wsListener, err := net.Listen("tcp", fmt.Sprintf(":%d", *wsPort))
	if err != nil {
		log.Fatal(err)
	}
	wssListener, err := net.Listen("tcp", fmt.Sprintf(":%d", *wssPort))
	if err != nil {
		log.Fatal(err)
	}
	go func() {
		log.Fatal(http.ServeTLS(wssListener, nil, *certPath, *keyPath))
	}()
	log.Printf("Starting WebSocket service on ports %d and %d", *wsPort, *wssPort)
	log.Fatal(http.Serve(wsListener, nil))
}
