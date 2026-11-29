// FLEX desktop: the Windows configuration window and tray icon. It embeds
// the server and keeps it running; closing the window hides it to the tray.
package main

import (
	"embed"
	"os"

	"github.com/wailsapp/wails/v2"
	"github.com/wailsapp/wails/v2/pkg/options"
	"github.com/wailsapp/wails/v2/pkg/options/assetserver"
)

//go:embed all:frontend/dist
var assets embed.FS

func main() {
	minimized := false // started by the "Start with Windows" entry, after an update or after a crash
	args := os.Args[1:]
	for i, a := range args {
		if a == "--minimized" {
			minimized = true
		}
		if a == watchFlag { // the crash watcher (watch.go): no window, no server
			if i+1 < len(args) {
				runWatcher(args[i+1])
			}
			return
		}
		if a == "--player" { // the full-screen player: its own process, no server
			url := ""
			if i+1 < len(args) {
				url = args[i+1]
			}
			runPlayer(url)
			return
		}
	}
	afterUpdate(os.Args[1:])
	app := NewApp()
	err := wails.Run(&options.App{
		Title:             "FLEX",
		Width:             960,
		Height:            760,
		MinWidth:          720,
		MinHeight:         520,
		StartHidden:       minimized,
		HideWindowOnClose: true,
		// a second FLEX.exe would fight over the ports; show this one instead
		SingleInstanceLock: &options.SingleInstanceLock{
			UniqueId:               "flex-desktop-5aa9ff",
			OnSecondInstanceLaunch: func(options.SecondInstanceData) { app.ShowWindow() },
		},
		AssetServer: &assetserver.Options{Assets: assets},
		OnStartup:   app.startup,
		OnShutdown:  app.shutdown,
		Bind:        []any{app},
	})
	if err != nil {
		app.log.Error("closing: the window could not run", "err", err)
		panic(err)
	}
	app.log.Info("closed")
}
