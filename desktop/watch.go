package main

// FLEX is meant to stay in the tray for weeks, and nothing brought it back
// when it died: a crash (a Go panic or fatal error, an access violation) just
// left the tray empty until somebody noticed. So each FLEX starts a second,
// tiny copy of itself with --watch <pid>, which does nothing but wait for
// that process to end. If it ended in a crash, the watcher starts FLEX again,
// in the tray; after an orderly exit (Quit, an update) it just goes away.
//
// "A crash" is any exit code but 0 and 1: the Go runtime exits with 2, a
// fault outside Go with the fault's own code, while 1 is what Task Manager's
// "End task" leaves, and somebody ending FLEX that way means it. Three
// restarts inside ten minutes and the watcher gives up, so a FLEX that
// can't start doesn't come back forever.

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"time"
)

const (
	watchFlag      = "--watch"
	afterCrashFlag = "--after-crash"
	restartLimit   = 3
	restartWindow  = 10 * time.Minute
)

// startWatcher runs in the real FLEX, once it holds the instance lock.
func (a *App) startWatcher() {
	exe, err := os.Executable()
	if err != nil {
		a.log.Warn("crash watcher: not started", "err", err)
		return
	}
	cmd := exec.Command(exe, watchFlag, strconv.Itoa(os.Getpid()))
	if err := cmd.Start(); err != nil {
		a.log.Warn("crash watcher: not started", "err", err)
		return
	}
	a.log.Info("crash watcher started", "pid", cmd.Process.Pid)
	cmd.Process.Release()
}

// runWatcher is the whole of a FLEX.exe started with --watch <pid>.
func runWatcher(pidArg string) {
	pid, err := strconv.Atoi(pidArg)
	if err != nil {
		return
	}
	watch(pid, filepath.Join(logDir(), "flex.log"), filepath.Join(logDir(), "restarts.txt"), 2*time.Second, func() error {
		exe, err := os.Executable()
		if err != nil {
			return err
		}
		return exec.Command(exe, "--minimized", afterCrashFlag).Start()
	})
}

// watch waits for the process to end and calls start if it crashed. It says
// what it did at the end of that run's log, and keeps the times of its
// restarts in the history file. It reports whether it started FLEX again.
func watch(pid int, logName, history string, pause time.Duration, start func() error) bool {
	p, err := os.FindProcess(pid)
	if err != nil {
		return false
	}
	st, err := p.Wait() // on Windows this waits for any process
	if err != nil {
		return false
	}
	code := st.ExitCode()
	if !crashed(code) {
		return false
	}
	now := time.Now()
	recent := recentRestarts(history, now)
	if len(recent) >= restartLimit {
		watchNote(logName, fmt.Sprintf("FLEX ended with exit code %#x; it was already restarted %d times in the last %s, so it is left closed",
			uint32(code), len(recent), restartWindow))
		return false
	}
	time.Sleep(pause) // let the ports and the instance lock go
	if err := start(); err != nil {
		watchNote(logName, fmt.Sprintf("FLEX ended with exit code %#x; starting it again failed: %v", uint32(code), err))
		return false
	}
	watchNote(logName, fmt.Sprintf("FLEX ended with exit code %#x; started again", uint32(code)))
	lines := make([]string, 0, len(recent)+1)
	for _, t := range append(recent, now) {
		lines = append(lines, strconv.FormatInt(t.Unix(), 10))
	}
	os.WriteFile(history, []byte(strings.Join(lines, "\n")+"\n"), 0o644)
	return true
}

func crashed(code int) bool { return code != 0 && code != 1 }

// recentRestarts reads the history file: the restarts inside the window.
func recentRestarts(history string, now time.Time) []time.Time {
	b, err := os.ReadFile(history)
	if err != nil {
		return nil
	}
	var out []time.Time
	for _, f := range strings.Fields(string(b)) {
		n, err := strconv.ParseInt(f, 10, 64)
		if err != nil {
			continue
		}
		if t := time.Unix(n, 0); !t.After(now) && now.Sub(t) < restartWindow {
			out = append(out, t)
		}
	}
	return out
}

func watchNote(logName, msg string) {
	f, err := os.OpenFile(logName, os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0o644)
	if err != nil {
		return
	}
	defer f.Close()
	fmt.Fprintf(f, "\ntime=%s level=WARN msg=%q\n", time.Now().Format("2006-01-02T15:04:05.000Z07:00"), "crash watcher: "+msg)
}
