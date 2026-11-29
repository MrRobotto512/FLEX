package main

import (
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"
)

// TestMain lets the test binary stand in for a FLEX that ends with a given
// exit code.
func TestMain(m *testing.M) {
	if c := os.Getenv("FLEX_TEST_EXIT"); c != "" {
		n, _ := strconv.Atoi(c)
		time.Sleep(200 * time.Millisecond)
		os.Exit(n)
	}
	os.Exit(m.Run())
}

func endingWith(t *testing.T, code int) int {
	t.Helper()
	cmd := exec.Command(os.Args[0])
	cmd.Env = append(os.Environ(), "FLEX_TEST_EXIT="+strconv.Itoa(code))
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	return cmd.Process.Pid
}

func TestWatchRestartsOnlyAfterACrash(t *testing.T) {
	for _, c := range []struct {
		code int
		want bool
	}{{0, false}, {1, false}, {2, true}, {3, true}} {
		dir := t.TempDir()
		logName, history := filepath.Join(dir, "flex.log"), filepath.Join(dir, "restarts.txt")
		started := 0
		got := watch(endingWith(t, c.code), logName, history, 0, func() error { started++; return nil })
		if got != c.want || (started == 1) != c.want {
			t.Errorf("exit code %d: restarted=%v, start called %d times; want restarted=%v", c.code, got, started, c.want)
		}
		b, _ := os.ReadFile(logName)
		if c.want != strings.Contains(string(b), "started again") {
			t.Errorf("exit code %d: log says %q", c.code, b)
		}
	}
}

func TestWatchGivesUpOnACrashLoop(t *testing.T) {
	dir := t.TempDir()
	logName, history := filepath.Join(dir, "flex.log"), filepath.Join(dir, "restarts.txt")
	started := 0
	for i := 0; i < restartLimit+2; i++ {
		watch(endingWith(t, 2), logName, history, 0, func() error { started++; return nil })
	}
	if started != restartLimit {
		t.Errorf("started %d times, want %d", started, restartLimit)
	}
	b, _ := os.ReadFile(logName)
	if !strings.Contains(string(b), "left closed") {
		t.Errorf("log doesn't say it gave up: %q", b)
	}
}

func TestOldRestartsDontCount(t *testing.T) {
	history := filepath.Join(t.TempDir(), "restarts.txt")
	now := time.Now()
	old := strconv.FormatInt(now.Add(-2*restartWindow).Unix(), 10)
	fresh := strconv.FormatInt(now.Add(-time.Minute).Unix(), 10)
	os.WriteFile(history, []byte(old+"\n"+old+"\n"+old+"\n"+fresh+"\n"), 0o644)
	if n := len(recentRestarts(history, now)); n != 1 {
		t.Errorf("%d recent restarts, want 1", n)
	}
}
