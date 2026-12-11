// Copyright (c) 2023-2026, Nubificus LTD
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

package agentproto

import (
	"fmt"
	"net"
	"time"
)

// RelayProbeStream is the stream the relay probe opens on. A session never
// uses it, since a client never picks stream 0 for one.
const RelayProbeStream = 0

// relayProbeWait bounds how long RelayProbe waits for the agent's answer.
const relayProbeWait = 3 * time.Second

// RelayProbe checks that the agent is behind conn, a unix socket that the
// monitor relays straight to the agent's vsock port, as hvi's agent socket
// does.
//
// The relay has no CONNECT reply. Each connection opens a vsock stream to the
// guest, and a guest with no listener yet resets it, which the host reads as
// EOF. A connection still waiting for a booting guest looks the same as an
// accepted one. So this sends the agent an open request with an empty
// payload on the probe stream. The agent answers it with an Error frame and
// starts nothing. That frame proves the agent accepted the connection, which
// a caller may then go on using for a session, or close: the agent reads a
// connection closed before any request as a clean end of session.
func RelayProbe(conn net.Conn) error {
	if err := WriteFrame(conn, TypeOpen, RelayProbeStream, nil); err != nil {
		return err
	}
	_ = conn.SetReadDeadline(time.Now().Add(relayProbeWait))
	defer func() { _ = conn.SetReadDeadline(time.Time{}) }()
	f, err := ReadFrame(conn)
	if err != nil {
		return fmt.Errorf("the agent did not answer the probe: %w", err)
	}
	if f.Type != TypeError || f.Stream != RelayProbeStream {
		return fmt.Errorf("unexpected answer to the probe: frame type %d on stream %d", f.Type, f.Stream)
	}
	return nil
}
