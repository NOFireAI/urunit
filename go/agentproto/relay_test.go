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
	"io"
	"net"
	"testing"
)

// The agent answers the probe's empty open request with an Error frame on the
// probe stream, which is what the probe waits for.
func TestRelayProbeAcceptsTheAgentsError(t *testing.T) {
	t.Parallel()

	client, server := net.Pipe()
	defer client.Close()
	go func() {
		defer server.Close()
		f, err := ReadFrame(server)
		if err != nil || f.Type != TypeOpen || f.Stream != RelayProbeStream || len(f.Payload) != 0 {
			return
		}
		_ = WriteJSON(server, TypeError, f.Stream, Error{Message: "bad open request"})
		_, _ = io.Copy(io.Discard, server)
	}()

	if err := RelayProbe(client); err != nil {
		t.Fatalf("RelayProbe: %v", err)
	}
}

// The probe accepts only the agent's Error frame on the probe stream.
func TestRelayProbeRejectsOtherFrames(t *testing.T) {
	t.Parallel()

	client, server := net.Pipe()
	defer client.Close()
	go func() {
		defer server.Close()
		_, _ = ReadFrame(server)
		_ = WriteFrame(server, TypeStdout, RelayProbeStream, []byte("x"))
		_, _ = io.Copy(io.Discard, server)
	}()

	if err := RelayProbe(client); err == nil {
		t.Fatal("expected an error for a non-Error answer")
	}
}

// A relay whose guest is not listening yet closes the connection, which the
// probe reads as EOF.
func TestRelayProbeFailsOnAClosedRelay(t *testing.T) {
	t.Parallel()

	client, server := net.Pipe()
	defer client.Close()
	go func() {
		_, _ = ReadFrame(server)
		_ = server.Close()
	}()

	if err := RelayProbe(client); err == nil {
		t.Fatal("expected an error for a relay that closed the connection")
	}
}
