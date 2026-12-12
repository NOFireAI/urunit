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

// Package urunitconf writes the configuration urunit reads at boot: the
// application's environment, its identity and command, and the block volumes
// urunit mounts.
//
// Every record, section markers included, ends with a NUL character, which
// cannot appear in an environment variable or an argument, so values are
// written verbatim, new lines included.
package urunitconf

import (
	"strconv"
	"strings"
)

// The section markers.
const (
	envStart  = "UES"
	envEnd    = "UEE"
	procStart = "UCS"
	procEnd   = "UCE"
	blkStart  = "UBS"
	blkEnd    = "UBE"
	pad       = "PAD"
)

// Process is the identity, working directory, command and resource limits of
// the application. An empty Args leaves the command to the kernel command
// line.
type Process struct {
	UID     uint32
	GID     uint32
	WorkDir string
	Args    []string
	Rlimits []Rlimit
}

// Rlimit is a resource limit urunit sets before it starts the application.
// Type is the OCI name of the limit, such as RLIMIT_NOFILE, and
// math.MaxUint64 means no limit. The fields are those of the runtime spec's
// POSIXRlimit, in the same order, so one converts to the other.
type Rlimit struct {
	Type string
	Hard uint64
	Soft uint64
}

// Block is a block volume urunit mounts: the device it finds by ID, at
// MountPoint in the guest.
type Block struct {
	ID         string
	MountPoint string
}

// Config is a urunit configuration.
type Config struct {
	Env    []string
	Proc   Process
	Blocks []Block
}

// String renders c in urunit's record format.
func (c Config) String() string {
	var w writer
	w.section(envStart, envEnd, func() {
		for _, e := range c.Env {
			w.record(e)
		}
	})
	w.section(procStart, procEnd, func() {
		w.record("UID:", strconv.FormatUint(uint64(c.Proc.UID), 10))
		w.record("GID:", strconv.FormatUint(uint64(c.Proc.GID), 10))
		w.record("WD:", c.Proc.WorkDir)
		if len(c.Proc.Args) > 0 {
			w.record("ARC:", strconv.Itoa(len(c.Proc.Args)))
			for _, a := range c.Proc.Args {
				w.record("ARV:", a)
			}
		}
		for _, r := range c.Proc.Rlimits {
			w.record("RLIMIT:", r.Type, ":", strconv.FormatUint(r.Soft, 10), ":",
				strconv.FormatUint(r.Hard, 10))
		}
	})
	w.section(blkStart, blkEnd, func() {
		for _, b := range c.Blocks {
			w.record("ID:", b.ID)
			w.record("MP:", b.MountPoint)
		}
	})
	return w.sb.String()
}

// Padded renders c, ends it with a PAD record and pads it with new lines to a
// multiple of size bytes, for a configuration read from a block device. urunit
// ignores everything after PAD.
func (c Config) Padded(size int) string {
	var w writer
	w.sb.WriteString(c.String())
	w.record(pad)
	for w.sb.Len()%size != 0 {
		w.sb.WriteByte('\n')
	}
	return w.sb.String()
}

type writer struct {
	sb strings.Builder
}

// record writes the concatenation of parts as one record.
func (w *writer) record(parts ...string) {
	for _, p := range parts {
		w.sb.WriteString(p)
	}
	w.sb.WriteByte(0)
}

func (w *writer) section(start, end string, body func()) {
	w.record(start)
	body()
	w.record(end)
}
