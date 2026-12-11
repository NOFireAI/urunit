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

// Package tests drives the urunit binary as the supervisor (PID 1) of an
// application and as the exec agent, with the agentproto client and a
// configuration from urunitconf, so a change to either side of the protocol
// or the configuration shows up here. They run the binary URUNIT_BIN names
// and skip when it is unset:
//
//	make test_go
//
// builds urunit and runs them.
package tests
