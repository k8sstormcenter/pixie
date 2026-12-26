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
	"bytes"
	"crypto/tls"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"log"
	"net/http"
	"time"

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

	// Pixie takes the time of a write when the system call returns, which can be after the other
	// side answered. The pause keeps an answer apart from the next message on the stream.
	pauseBetweenExchanges = 100 * time.Millisecond
)

type request struct {
	ID     int    `json:"id"`
	Method string `json:"method"`
}

func exchange(url string, iters int) {
	config, err := websocket.NewConfig(url, "http://localhost/")
	if err != nil {
		log.Fatal(err)
	}
	config.Protocol = []string{echoSubprotocol}
	config.TlsConfig = &tls.Config{InsecureSkipVerify: true}
	ws, err := websocket.DialConfig(config)
	if err != nil {
		log.Fatal(err)
	}
	defer ws.Close()

	for i := 0; i < iters; i++ {
		msg := fmt.Sprintf("hello-%d", i)
		if err := websocket.Message.Send(ws, msg); err != nil {
			log.Fatal(err)
		}
		var reply string
		if err := websocket.Message.Receive(ws, &reply); err != nil {
			log.Fatal(err)
		}
		if reply != msg {
			log.Fatalf("got %q, want %q", reply, msg)
		}
	}

	binary := []byte{0x01, 0x02, 'h', 'i'}
	if err := websocket.Message.Send(ws, binary); err != nil {
		log.Fatal(err)
	}
	var reply []byte
	if err := websocket.Message.Receive(ws, &reply); err != nil {
		log.Fatal(err)
	}
	if !bytes.Equal(reply, binary) {
		log.Fatalf("got %q, want %q", reply, binary)
	}
}

func dial(url string, subprotocol string, compress bool) *gorilla.Conn {
	dialer := gorilla.Dialer{
		Subprotocols:      []string{subprotocol},
		EnableCompression: compress,
		TLSClientConfig:   &tls.Config{InsecureSkipVerify: true},
	}
	ws, _, err := dialer.Dial(url, nil)
	if err != nil {
		log.Fatal(err)
	}
	return ws
}

// exchangeCompressed sends messages that are compressed with permessage-deflate, and expects them
// back.
func exchangeCompressed(url string, iters int) {
	ws := dial(url, echoSubprotocol, true)
	defer ws.Close()

	for i := 0; i < iters; i++ {
		msg := fmt.Sprintf("compressed-hello-%d", i)
		if err := ws.WriteMessage(gorilla.TextMessage, []byte(msg)); err != nil {
			log.Fatal(err)
		}
		_, reply, err := ws.ReadMessage()
		if err != nil {
			log.Fatal(err)
		}
		if string(reply) != msg {
			log.Fatalf("got %q, want %q", reply, msg)
		}
	}
}

// call sends requests, and expects a response to each.
func call(url string, iters int) {
	ws := dial(url, callSubprotocol, false)
	defer ws.Close()

	for i := 0; i < iters; i++ {
		req, err := json.Marshal(request{ID: i, Method: "greet"})
		if err != nil {
			log.Fatal(err)
		}
		if err := ws.WriteMessage(gorilla.TextMessage, req); err != nil {
			log.Fatal(err)
		}
		if _, _, err := ws.ReadMessage(); err != nil {
			log.Fatal(err)
		}
	}
}

// forward opens the two streams of a forwarded port on a SPDY connection inside the messages, the
// way kubectl does, and sends bytes on the data stream that it expects back.
func forward(url string, iters int) {
	ws := dial(url, tunnelSubprotocol, false)
	conn, err := spdystream.NewConnection(tunnel.NewConn(ws), false)
	if err != nil {
		log.Fatal(err)
	}
	defer conn.Close()
	go conn.Serve(spdystream.NoOpStreamHandler)

	headers := http.Header{}
	headers.Set("port", "80")
	headers.Set("requestid", "0")
	headers.Set("streamtype", "error")
	errorStream, err := conn.CreateStream(headers, nil, false)
	if err != nil {
		log.Fatal(err)
	}
	// Nothing is sent on the error stream.
	if err := errorStream.Close(); err != nil {
		log.Fatal(err)
	}

	headers.Set("streamtype", "data")
	dataStream, err := conn.CreateStream(headers, nil, false)
	if err != nil {
		log.Fatal(err)
	}
	if err := dataStream.Wait(); err != nil {
		log.Fatal(err)
	}
	for i := 0; i < iters; i++ {
		if i > 0 {
			time.Sleep(pauseBetweenExchanges)
		}
		msg := []byte(fmt.Sprintf("forwarded-hello-%d", i))
		if _, err := dataStream.Write(msg); err != nil {
			log.Fatal(err)
		}
		reply := make([]byte, len(msg))
		if _, err := io.ReadFull(dataStream, reply); err != nil {
			log.Fatal(err)
		}
		if !bytes.Equal(reply, msg) {
			log.Fatalf("got %q, want %q", reply, msg)
		}
	}
	if err := dataStream.Close(); err != nil {
		log.Fatal(err)
	}
}

// receive reads a number of messages that the server sends without being asked.
func receive(url string, subprotocol string, messages int) {
	ws := dial(url, subprotocol, false)
	defer ws.Close()

	for i := 0; i < messages; i++ {
		if _, _, err := ws.ReadMessage(); err != nil {
			log.Fatal(err)
		}
	}
}

func main() {
	address := flag.String("address", "127.0.0.1", "Server address.")
	wsPort := flag.Int("ws_port", 50200, "Port of the plaintext WebSocket listener.")
	wssPort := flag.Int("wss_port", 50201, "Port of the TLS WebSocket listener.")
	iters := flag.Int("iters", 3, "Number of text messages per connection.")
	mode := flag.String("mode", "echo", "What to do: echo, deflate, call, tunnel, push or copy.")
	flag.Parse()

	wsURL := fmt.Sprintf("ws://%s:%d", *address, *wsPort)
	wssURL := fmt.Sprintf("wss://%s:%d", *address, *wssPort)
	switch *mode {
	case "echo":
		exchange(wsURL+"/echo", *iters)
		exchange(wssURL+"/echo", *iters)
	case "deflate":
		exchangeCompressed(wsURL+"/deflate", *iters)
	case "call":
		call(wsURL+"/call", *iters)
	case "tunnel":
		forward(wsURL+"/tunnel", *iters)
	case "push":
		receive(wsURL+"/push", pushSubprotocol, 3)
		receive(wssURL+"/push", pushSubprotocol, 3)
	case "copy":
		receive(wsURL+"/exec?command=tar", execSubprotocol, 4)
		receive(wssURL+"/exec?command=tar", execSubprotocol, 4)
	default:
		log.Fatalf("unknown mode %q", *mode)
	}
	log.Print("WebSocket client done")
}
