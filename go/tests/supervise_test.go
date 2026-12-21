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

//go:build linux

package tests

// These tests run the binary in supervisor mode (URUNIT_MODE=supervise)
// with a URUNIT_CONFIG, an application and the in-process agent. The
// supervisor ends with a reboot. The tests skip when the process may issue
// one, so they can never power off a host.

import (
	"errors"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"

	"github.com/NOFireAI/urunit/go/agentproto"
	"github.com/NOFireAI/urunit/go/urunitconf"
	"golang.org/x/sys/unix"
)

// supervisorCaps distinguishes what the test can do now from what the
// supervisor might be able to do after exec.
func supervisorCaps(t *testing.T) (effective, potential uint64) {
	t.Helper()
	b, err := os.ReadFile("/proc/thread-self/status")
	if err != nil {
		t.Skipf("cannot read the capabilities: %v", err)
	}
	read := func(field string) uint64 {
		t.Helper()
		for line := range strings.Lines(string(b)) {
			if v, ok := strings.CutPrefix(line, field); ok {
				caps, err := strconv.ParseUint(strings.TrimSpace(v), 16, 64)
				if err != nil {
					t.Skipf("cannot parse %q: %v", line, err)
				}
				return caps
			}
		}
		t.Skipf("no %s in /proc/thread-self/status", field)
		return 0
	}
	effective = read("CapEff:")
	potential = effective
	if os.Geteuid() == 0 {
		// Root can regain capabilities from the bounding set on exec.
		potential |= read("CapBnd:")
	}
	return effective, potential
}

// setupSupervisor returns the binary and a directory shared by the test
// and the supervisor. Mount /tmp before creating any files in it.
func setupSupervisor(t *testing.T) (bin, dir string) {
	t.Helper()
	effective, potential := supervisorCaps(t)
	if potential&(1<<unix.CAP_SYS_BOOT) != 0 {
		t.Skip("the supervisor could reboot with CAP_SYS_BOOT")
	}
	bin, err := filepath.Abs(agentBin)
	if err != nil {
		t.Fatal(err)
	}
	if potential&(1<<unix.CAP_SYS_ADMIN) != 0 {
		if effective&(1<<unix.CAP_SYS_ADMIN) == 0 {
			t.Skip("the supervisor may gain CAP_SYS_ADMIN, but the test cannot isolate its mounts")
		}
		bin = privateSupervisorMounts(t, bin)
	}
	return bin, t.TempDir()
}

// privateSupervisorMounts is the equivalent of unshare -m followed by
// mounting a tmpfs on /tmp. Return a path to urunit inside the namespace.
func privateSupervisorMounts(t *testing.T, bin string) string {
	t.Helper()
	check := func(op string, err error) {
		t.Helper()
		if errors.Is(err, unix.EPERM) {
			t.Skipf("cannot isolate supervisor mounts: %s: %v", op, err)
		}
		if err != nil {
			t.Fatalf("%s: %v", op, err)
		}
	}

	// Mount namespaces belong to threads. Keep this test and its cleanups
	// on one thread and let Go retire it when the test goroutine exits.
	runtime.LockOSThread()
	check("unshare mount namespace", unix.Unshare(unix.CLONE_NEWNS))
	check("make mounts private", unix.Mount("", "/", "", unix.MS_REC|unix.MS_PRIVATE, ""))

	// URUNIT_BIN itself may be under /tmp.
	binary, err := os.ReadFile(bin)
	if err != nil {
		t.Fatal(err)
	}
	check("mount private /tmp", unix.Mount("tmpfs", "/tmp", "tmpfs", unix.MS_NOSUID|unix.MS_NODEV, "mode=1777"))
	t.Setenv("TMPDIR", "/tmp")
	bin = "/tmp/urunit"
	if err := os.WriteFile(bin, binary, 0o700); err != nil {
		t.Fatal(err)
	}
	return bin
}

// TestSupervisorRunsAppAndAgent checks the supervisor end to end: it reads
// URUNIT_CONFIG, starts the agent before the app, runs the app with the
// environment of the configuration, and asks the agent to exit once the app
// has exited.
func TestSupervisorRunsAppAndAgent(t *testing.T) {
	bin, dir := setupSupervisor(t)
	marker := filepath.Join(dir, "marker")

	// The configuration is what a runtime writes: NUL-terminated records, a
	// value with a new line and a variable that starts with the end marker.
	conf := urunitconf.Config{
		Env:  []string{"SUPERVISED=from-config", "MULTI=line1\nline2", "UEE_MODE=1", "LAST=ok"},
		Proc: urunitconf.Process{UID: uint32(os.Getuid()), GID: uint32(os.Getgid()), WorkDir: dir}, //nolint:gosec // G115: Linux uids and gids are 32-bit
	}.String()
	script := `printf '%s|%s|%s|%s|%s' "$SUPERVISED" "$MULTI" "$UEE_MODE" "$LAST" "$(pwd)" > "$1.tmp" && mv "$1.tmp" "$1"; ` +
		`while [ ! -e "$2" ]; do sleep 0.05; done; exit 3`
	_, conn, shutdown := startSupervisor(t, bin, dir, conf, script)

	// The app runs with the environment of the configuration.
	if !waitFor(testDeadline, func() bool {
		b, err := os.ReadFile(marker)
		return err == nil && len(b) > 0
	}) {
		t.Fatalf("the app did not run with the environment of URUNIT_CONFIG")
	}
	got, err := os.ReadFile(marker)
	if err != nil {
		t.Fatalf("read marker: %v", err)
	}
	if want := "from-config|line1\nline2|1|ok|" + dir; string(got) != want {
		t.Fatalf("the app saw %q, want %q", got, want)
	}

	// The agent runs next to the app and serves exec sessions.
	stdout, _, code := runSession(t, conn, 1, agentproto.OpenRequest{
		Argv: []string{"/bin/sh", "-c", "echo agent-up"},
	})
	if stdout != "agent-up\n" || code != 0 {
		t.Fatalf("exec through the agent: stdout %q, exit %d", stdout, code)
	}
	_ = conn.Close()

	// The app exits and the supervisor goes on to the shutdown, which
	// fails without CAP_SYS_BOOT.
	log := shutdown()
	if !strings.Contains(log, "reboot") {
		t.Errorf("the supervisor did not reach the reboot; log:\n%s", log)
	}
}

// TestSupervisorWithoutAgent checks that no agent runs when the staged
// binary is missing, and that the app still starts.
func TestSupervisorWithoutAgent(t *testing.T) {
	bin, dir := setupSupervisor(t)
	marker := filepath.Join(dir, "marker")
	sock := agentSocketPath(t)

	cmd := exec.Command(bin, "/bin/sh", "-c", `echo ran > "$1"`, "sh", marker)
	cmd.Env = append(os.Environ(),
		"URUNIT_MODE=supervise",
		"URUNIT_STAGED_BIN="+filepath.Join(dir, "missing"),
		"URUNIT_AGENT_TRANSPORT=unix:"+sock)
	_ = cmd.Run() // the shutdown fails without CAP_SYS_BOOT
	if b, err := os.ReadFile(marker); err != nil || strings.TrimSpace(string(b)) != "ran" {
		t.Fatalf("the app did not run: %q, %v", b, err)
	}
	if _, err := os.Stat(sock); err == nil {
		t.Errorf("an agent socket exists without a staged binary")
	}
}

// TestSupervisorAgentProcMounts checks that loading the agent's limits
// doesn't add a /proc mount to the application's mount namespace.
func TestSupervisorAgentProcMounts(t *testing.T) {
	bin, dir := setupSupervisor(t)
	conf := "UCS\x00RLIMIT:RLIMIT_NOFILE:64:128\x00UCE\x00"
	if err := os.WriteFile(filepath.Join(dir, "urunit.conf"), []byte(conf), 0o600); err != nil {
		t.Fatal(err)
	}

	procMounts := func(staged string) int {
		t.Helper()
		cmd := exec.Command(bin, "/bin/cat", "/proc/self/mountinfo")
		// Start each run with the same mounts and keep changes private.
		cmd.SysProcAttr = &syscall.SysProcAttr{Unshareflags: syscall.CLONE_NEWNS}
		cmd.Dir = dir
		cmd.Env = append(os.Environ(),
			"URUNIT_MODE=supervise",
			"URUNIT_CONFIG=urunit.conf",
			"URUNIT_STAGED_BIN="+staged,
			"URUNIT_AGENT_TRANSPORT=unix:agent.sock")
		out, err := cmd.Output()
		if errors.Is(err, syscall.EPERM) {
			t.Skip("cannot create a private mount namespace")
		}
		// The supervisor's final reboot fails without CAP_SYS_BOOT.
		var exit *exec.ExitError
		if !errors.As(err, &exit) || !strings.Contains(string(exit.Stderr), "reboot") {
			t.Fatalf("supervisor with staged binary %q: %v", staged, err)
		}
		count := 0
		for _, line := range strings.Split(string(out), "\n") {
			if fields := strings.Fields(line); len(fields) >= 5 && fields[4] == "/proc" {
				count++
			}
		}
		if count == 0 {
			t.Fatalf("no /proc mount in app output, supervisor log:\n%s", exit.Stderr)
		}
		return count
	}

	without := procMounts("missing")
	if with := procMounts(bin); with != without {
		t.Errorf("app saw %d /proc mounts with the agent, %d without", with, without)
	}
}

// limitOf returns the soft and hard values of the row of a /proc/<pid>/limits
// table that starts with name, e.g. "Max open files".
func limitOf(t *testing.T, table, name string) (soft, hard string) {
	t.Helper()
	for _, l := range strings.Split(table, "\n") {
		rest, ok := strings.CutPrefix(l, name)
		if !ok {
			continue
		}
		f := strings.Fields(rest)
		if len(f) < 2 {
			t.Fatalf("short row %q", l)
		}
		return f[0], f[1]
	}
	t.Fatalf("no %q row in:\n%s", name, table)
	return "", ""
}

// TestSupervisorLimitsTheContainerOnly checks that the RLIMIT records apply
// to the application and to every exec session, but not to the supervisor or
// the agent, as runc applies them to the container process only. A session
// that runs out of CPU time is killed, and the agent goes on serving sessions.
func TestSupervisorLimitsTheContainerOnly(t *testing.T) {
	bin, dir := setupSupervisor(t)
	marker := filepath.Join(dir, "marker")

	conf := urunitconf.Config{
		Proc: urunitconf.Process{
			UID:     uint32(os.Getuid()), //nolint:gosec // G115: Linux uids are 32-bit
			GID:     uint32(os.Getgid()), //nolint:gosec // G115: Linux gids are 32-bit
			WorkDir: dir,
			Rlimits: []urunitconf.Rlimit{
				{Type: "RLIMIT_NOFILE", Soft: 64, Hard: 128},
				{Type: "RLIMIT_CPU", Soft: 1, Hard: 2},
			},
		},
	}.String()
	script := `cat /proc/self/limits > "$1.tmp" && mv "$1.tmp" "$1"; ` +
		`while [ ! -e "$2" ]; do sleep 0.05; done`
	pid, conn, shutdown := startSupervisor(t, bin, dir, conf, script)

	// The application runs under the limits.
	if !waitFor(testDeadline, func() bool {
		b, err := os.ReadFile(marker)
		return err == nil && len(b) > 0
	}) {
		t.Fatalf("the app did not run")
	}
	app, err := os.ReadFile(marker)
	if err != nil {
		t.Fatalf("read marker: %v", err)
	}
	if s, h := limitOf(t, string(app), "Max open files"); s != "64" || h != "128" {
		t.Errorf("the app has open files %s:%s, want 64:128", s, h)
	}
	if s, h := limitOf(t, string(app), "Max cpu time"); s != "1" || h != "2" {
		t.Errorf("the app has cpu time %s:%s, want 1:2", s, h)
	}

	// An exec session runs under the limits too. Its parent is the agent,
	// which, like the supervisor, keeps its own.
	stdout, stderr, code := runSession(t, conn, 1, agentproto.OpenRequest{
		Argv: []string{"/bin/sh", "-c",
			`cat /proc/self/limits; echo ===; cat /proc/$PPID/limits; echo ===; cat /proc/` +
				strconv.Itoa(pid) + `/limits`},
	})
	if code != 0 {
		t.Fatalf("limits session: exit %d, stderr %q", code, stderr)
	}
	tables := strings.Split(stdout, "===\n")
	if len(tables) != 3 {
		t.Fatalf("limits session printed %q", stdout)
	}
	for i, who := range []string{"the exec session", "the agent", "the supervisor"} {
		s, h := limitOf(t, tables[i], "Max open files")
		cs, ch := limitOf(t, tables[i], "Max cpu time")
		limited := s == "64" || h == "128" || cs == "1" || ch == "2"
		if want := i == 0; limited != want {
			t.Errorf("%s has open files %s:%s and cpu time %s:%s, limited %v, want %v",
				who, s, h, cs, ch, limited, want)
		}
	}

	// A session that spins past its CPU time is killed (SIGXCPU at 1 s, SIGKILL
	// at 2 s).
	start := time.Now()
	_, _, code = runSession(t, conn, 2, agentproto.OpenRequest{
		Argv: []string{"/bin/sh", "-c", "while :; do :; done"},
	})
	if code == 0 {
		t.Errorf("the spinning session exited 0")
	}
	if d := time.Since(start); d > testDeadline {
		t.Errorf("the spinning session took %v", d)
	}

	// The agent still serves sessions.
	stdout, _, code = runSession(t, conn, 3, agentproto.OpenRequest{
		Argv: []string{"/bin/sh", "-c", "echo agent-up"},
	})
	if stdout != "agent-up\n" || code != 0 {
		t.Fatalf("exec after the CPU limit: stdout %q, exit %d", stdout, code)
	}
	_ = conn.Close()

	shutdown()
}

// TestSupervisorKeepsProcMount checks that loading a configuration leaves
// the app with the same number of /proc mounts it inherited.
func TestSupervisorKeepsProcMount(t *testing.T) {
	bin, dir := setupSupervisor(t)
	conf := urunitconf.Config{
		Proc: urunitconf.Process{
			UID:     uint32(os.Getuid()), //nolint:gosec // G115: Linux uids are 32-bit
			GID:     uint32(os.Getgid()), //nolint:gosec // G115: Linux gids are 32-bit
			WorkDir: "/",
		},
	}.String()
	if err := os.WriteFile(filepath.Join(dir, "urunit.conf"), []byte(conf), 0o600); err != nil {
		t.Fatal(err)
	}

	before, err := os.ReadFile("/proc/thread-self/mountinfo")
	if err != nil {
		t.Fatal(err)
	}
	cmd := exec.Command(bin, "/bin/cat", "/proc/self/mountinfo")
	// Keep the supervisor's mounts private to this run.
	cmd.SysProcAttr = &syscall.SysProcAttr{Unshareflags: syscall.CLONE_NEWNS}
	cmd.Dir = dir
	cmd.Env = append(os.Environ(),
		"URUNIT_MODE=supervise",
		"URUNIT_CONFIG=urunit.conf",
		"URUNIT_STAGED_BIN=missing")
	out, err := cmd.Output()
	if errors.Is(err, syscall.EPERM) {
		t.Skip("cannot create a private mount namespace")
	}
	// The supervisor's final reboot fails without CAP_SYS_BOOT.
	var exit *exec.ExitError
	if !errors.As(err, &exit) || !strings.Contains(string(exit.Stderr), "reboot") {
		t.Fatalf("supervisor: %v", err)
	}

	procMounts := func(table []byte) int {
		count := 0
		for _, line := range strings.Split(string(table), "\n") {
			if fields := strings.Fields(line); len(fields) >= 5 && fields[4] == "/proc" {
				count++
			}
		}
		return count
	}
	if got, want := procMounts(out), procMounts(before); got == 0 || got != want {
		t.Errorf("app saw %d /proc mounts, want %d\nsupervisor log:\n%s", got, want, exit.Stderr)
	}
}

// agentPidfd keeps a handle to the agent even if the supervisor exits first.
// The agent itself listens on the Unix socket, in its own process group.
func agentPidfd(t *testing.T, conn *net.UnixConn) int {
	t.Helper()
	raw, err := conn.SyscallConn()
	if err != nil {
		t.Fatalf("agent socket: %v", err)
	}
	var pidfd int
	var peerErr error
	err = raw.Control(func(fd uintptr) {
		pidfd, peerErr = unix.GetsockoptInt(int(fd), unix.SOL_SOCKET, unix.SO_PEERPIDFD)
		if errors.Is(peerErr, unix.ENOPROTOOPT) {
			// Before Linux 6.5 the socket only supplies the peer PID.
			var cred *unix.Ucred
			cred, peerErr = unix.GetsockoptUcred(int(fd), unix.SOL_SOCKET, unix.SO_PEERCRED)
			if peerErr == nil {
				pidfd, peerErr = unix.PidfdOpen(int(cred.Pid), 0)
			}
		}
	})
	if err != nil || peerErr != nil {
		t.Fatalf("get agent pidfd: %v", errors.Join(err, peerErr))
	}
	return pidfd
}

func killAgent(t *testing.T, pidfd int) {
	t.Helper()
	if err := unix.PidfdSendSignal(pidfd, unix.SIGKILL, nil, 0); err != nil && !errors.Is(err, unix.ESRCH) {
		t.Errorf("kill agent: %v", err)
	}
}

// checkAgentExit checks the agent itself because WaitDelay can close the
// stderr pipe and let cmd.Wait return while the agent is still alive.
func checkAgentExit(t *testing.T, pidfd int) {
	t.Helper()
	defer unix.Close(pidfd)
	fds := []unix.PollFd{{Fd: int32(pidfd), Events: unix.POLLIN}} //nolint:gosec // G115: Linux file descriptors fit in a signed int.
	exited := func() bool {
		_, err := unix.Poll(fds, 0)
		if err != nil && !errors.Is(err, unix.EINTR) {
			t.Fatalf("poll agent pidfd: %v", err)
		}
		return fds[0].Revents&(unix.POLLIN|unix.POLLHUP) != 0
	}
	if waitFor(5*time.Second, exited) {
		return
	}
	t.Error("the agent is still running after supervisor shutdown")
	killAgent(t, pidfd)
	if !waitFor(2*time.Second, exited) {
		t.Error("timed out waiting for the agent after SIGKILL")
	}
}

const supervisorGrace = 2 * time.Second

// startSupervisor runs a shell script with the marker and release paths as
// $1 and $2. It returns the supervisor PID, an agent connection and a function
// that releases the app, waits for shutdown and returns the supervisor log.
func startSupervisor(t *testing.T, bin, dir, conf, script string) (int, net.Conn, func() string) {
	t.Helper()
	sock := agentSocketPath(t)
	cfg := filepath.Join(dir, "urunit.conf")
	marker := filepath.Join(dir, "marker")
	release := filepath.Join(dir, "release")
	if err := os.WriteFile(cfg, []byte(conf), 0o600); err != nil {
		t.Fatalf("write config: %v", err)
	}

	cmd := exec.Command(bin, "/bin/sh", "-c", script, "sh", marker, release)
	cmd.Env = append(os.Environ(),
		"URUNIT_MODE=supervise",
		"URUNIT_CONFIG="+cfg,
		"URUNIT_STAGED_BIN="+bin,
		"URUNIT_AGENT_TRANSPORT=unix:"+sock)
	var log strings.Builder
	cmd.Stderr = &log
	// A surviving child may hold the stderr pipe open after the supervisor exits.
	cmd.WaitDelay = supervisorGrace
	if err := cmd.Start(); err != nil {
		t.Fatalf("start supervisor: %v", err)
	}

	exited := make(chan struct{})
	go func() {
		_ = cmd.Wait() // The final reboot fails without CAP_SYS_BOOT.
		close(exited)
	}()

	agentFD := -1
	// Run the same shutdown on early test failure, before the temp dir is removed.
	shutdown := sync.OnceValue(func() string {
		if !stopSupervisor(t, cmd, release, agentFD, exited) {
			// Wait may still be copying stderr into log.
			return ""
		}
		return log.String()
	})
	t.Cleanup(func() {
		output := shutdown()
		if agentFD >= 0 {
			checkAgentExit(t, agentFD)
		}
		if t.Failed() {
			t.Logf("supervisor log:\n%s", output)
		}
	})

	// Register shutdown before dialing so a failed connection still releases the app.
	conn := dialAgent(t, sock)
	agentFD = agentPidfd(t, conn.(*net.UnixConn))
	return cmd.Process.Pid, conn, shutdown
}

// stopSupervisor releases the app and escalates to SIGTERM and SIGKILL if
// shutdown stalls. It reports whether cmd.Wait finished so the log is safe to read.
func stopSupervisor(t *testing.T, cmd *exec.Cmd, release string, agentFD int, exited <-chan struct{}) bool {
	t.Helper()
	wait := func(timeout time.Duration) bool {
		select {
		case <-exited:
			return true
		case <-time.After(timeout):
			return false
		}
	}

	if err := os.WriteFile(release, nil, 0o600); err != nil {
		t.Errorf("release the app: %v", err)
	} else if wait(testDeadline) {
		return true
	} else {
		t.Error("the supervisor did not exit after releasing the app")
	}

	// The supervisor forwards SIGTERM to the app, then stops the agent.
	if err := cmd.Process.Signal(syscall.SIGTERM); err != nil && !errors.Is(err, os.ErrProcessDone) {
		t.Errorf("signal supervisor: %v", err)
	}
	if wait(supervisorGrace) {
		return true
	}

	t.Error("supervisor did not exit after SIGTERM, forcing shutdown")
	if err := cmd.Process.Kill(); err != nil && !errors.Is(err, os.ErrProcessDone) {
		t.Errorf("kill supervisor: %v", err)
	}
	// The supervisor can no longer stop the agent when it reaps the app.
	if agentFD >= 0 {
		killAgent(t, agentFD)
	}
	if !wait(2 * supervisorGrace) {
		t.Error("timed out waiting for the supervisor after SIGKILL")
		return false
	}
	return true
}
