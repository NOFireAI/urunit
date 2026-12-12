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

package urunitconf

import (
	"math"
	"os"
	"path/filepath"
	"testing"
)

func golden() Config {
	return Config{
		Env:    []string{"PATH=/usr/bin:/bin", "MULTI=a\nb"},
		Proc:   Process{UID: 1000, GID: 100, WorkDir: "/work", Args: []string{"sh", "-c", "echo hi"}},
		Blocks: []Block{{ID: "vol0", MountPoint: "/data"}},
	}
}

// testdata/urunit.conf is the fixture the writers of other repositories check
// their output against.
func TestStringMatchesTheFixture(t *testing.T) {
	want, err := os.ReadFile(filepath.Join("testdata", "urunit.conf"))
	if err != nil {
		t.Fatal(err)
	}
	if got := golden().String(); got != string(want) {
		t.Fatalf("got %q\nwant %q", got, want)
	}
}

func TestNoArgsWritesNoCommand(t *testing.T) {
	c := Config{Proc: Process{WorkDir: "/"}}
	want := "UES\x00UEE\x00UCS\x00UID:0\x00GID:0\x00WD:/\x00UCE\x00UBS\x00UBE\x00"
	if got := c.String(); got != want {
		t.Fatalf("got %q want %q", got, want)
	}
}

// urunit reads RLIMIT:<name>:<soft>:<hard>, soft before hard, the reverse of
// the field order.
func TestRlimitsFollowTheCommand(t *testing.T) {
	c := Config{Proc: Process{
		WorkDir: "/",
		Args:    []string{"sh"},
		Rlimits: []Rlimit{
			{Type: "RLIMIT_NOFILE", Hard: 65536, Soft: 1024},
			{Type: "RLIMIT_CORE", Hard: math.MaxUint64, Soft: 0},
		},
	}}
	want := "UES\x00UEE\x00UCS\x00UID:0\x00GID:0\x00WD:/\x00ARC:1\x00ARV:sh\x00" +
		"RLIMIT:RLIMIT_NOFILE:1024:65536\x00" +
		"RLIMIT:RLIMIT_CORE:0:18446744073709551615\x00" +
		"UCE\x00UBS\x00UBE\x00"
	if got := c.String(); got != want {
		t.Fatalf("got %q want %q", got, want)
	}
}

func TestRlimitConvertsFromTheRuntimeSpec(t *testing.T) {
	type posixRlimit struct { // runtime-spec's specs.POSIXRlimit, tags dropped
		Type string
		Hard uint64
		Soft uint64
	}
	r := Rlimit(posixRlimit{Type: "RLIMIT_NOFILE", Hard: 2, Soft: 1})
	if r.Soft != 1 || r.Hard != 2 {
		t.Fatalf("got %+v", r)
	}
}

func TestPaddedEndsWithPADAndAlignment(t *testing.T) {
	got := golden().Padded(512)
	if len(got)%512 != 0 {
		t.Fatalf("length %d is not a multiple of 512", len(got))
	}
	base := golden().String()
	if got[:len(base)+4] != base+"PAD\x00" {
		t.Fatalf("no PAD record after the configuration: %q", got[:len(base)+4])
	}
}
