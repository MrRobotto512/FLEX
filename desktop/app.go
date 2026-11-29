package main

import (
	"context"
	"encoding/json"
	"fmt"
	"log/slog"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"

	"github.com/wailsapp/wails/v2/pkg/runtime"

	"flex/server"
	"flex/web"
)

// Settings is what the UI edits; it maps 1:1 onto server.Config and is
// persisted as JSON in %APPDATA%\FLEX\settings.json.
type Settings struct {
	Name            string   `json:"name"`
	Library         []string `json:"library"`
	TVLibrary       []string `json:"tv_library"`
	DataDir         string   `json:"data_dir"`
	HTTPPort        int      `json:"http_port"`
	DiscoveryPort   int      `json:"discovery_port"`
	TMDBKey         string   `json:"tmdb_key"`
	AIProvider      string   `json:"ai_provider"` // claude | openai | gemini; "" for none
	AIKey           string   `json:"ai_key"`
	AIModel         string   `json:"ai_model"` // "" for the provider's default
	FFmpeg          string   `json:"ffmpeg"`
	FFprobe         string   `json:"ffprobe"`
	Encoder         string   `json:"encoder"`
	TSEnabled       bool     `json:"ts_enabled"`
	TSAuthKey       string   `json:"ts_authkey"`
	TSHostname      string   `json:"ts_hostname"`
	PS5KeepLauncher bool     `json:"ps5_keep_launcher"`
	LinkServers     bool     `json:"link_servers"`    // list the other FLEX PCs' libraries too
	Prep            bool     `json:"prep"`            // season prep: upscale the season's titles ahead of time
	TopazDir        string   `json:"topaz_dir"`       // Topaz Video AI's folder on this PC, "" for the built-in shaders
	TopazModel      string   `json:"topaz_model"`     // its model, e.g. prob-3
	PlayerAtStart   bool     `json:"player_at_start"` // a media PC: open the full-screen player when FLEX starts
}

type Status struct {
	Running    bool                 `json:"running"`
	Error      string               `json:"error,omitempty"`
	LANAddrs   []string             `json:"lan_addrs"`
	Scan       server.ScanStatus    `json:"scan"`
	Autostart  bool                 `json:"autostart"`
	Version    string               `json:"version"`
	Encoder    string               `json:"encoder"`
	Transcodes []server.SessionInfo `json:"transcodes"`
	Peers      []server.PeerInfo    `json:"peers"`     // linked FLEX PCs
	HomeRows   string               `json:"home_rows"` // who makes the home screen's rows
	Upscalers  map[string]string    `json:"upscalers"` // AI upscalers: "ok (…x real time)" or why not
	Prep       []server.PrepItem    `json:"prep"`      // season prep list
	PrepEngine string               `json:"prep_engine"`
	PrepWhy    string               `json:"prep_why,omitempty"`

	// first run on a PC without FFmpeg: the server starts once it is downloaded
	FFmpegDownloading bool    `json:"ffmpeg_downloading"`
	FFmpegProgress    float64 `json:"ffmpeg_progress"` // 0..1
	FFmpegError       string  `json:"ffmpeg_error,omitempty"`

	TSEnabled    bool   `json:"ts_enabled"`
	TSState      string `json:"ts_state"`
	TSDNS        string `json:"ts_dns"`
	TSIP         string `json:"ts_ip"`
	TSNeedsLogin bool   `json:"ts_needs_login"`
	TSError      string `json:"ts_error,omitempty"`
}

type App struct {
	ctx      context.Context
	log      *slog.Logger
	settings Settings

	mu     sync.Mutex
	srv    *server.Server
	cancel context.CancelFunc
	runErr string
	ff     ffmpegFetch

	up updater
}

type ffmpegFetch struct {
	running     bool
	done, total int64
	err         string
}

func NewApp() *App {
	return &App{log: slog.New(slog.NewTextHandler(os.Stderr, nil))}
}

func (a *App) startup(ctx context.Context) {
	a.ctx = ctx
	a.log = openLog() // here, not earlier: a second FLEX.exe never gets this far
	a.startWatcher()
	a.settings = loadSettings()
	a.startServer()
	a.startTray()
	go a.watchUpdates()
	if a.settings.PlayerAtStart {
		go a.openPlayerWhenUp()
	}
}

// openPlayerWhenUp waits for the server to answer (FFmpeg may be downloading
// first), then opens the player once.
func (a *App) openPlayerWhenUp() {
	url := fmt.Sprintf("http://127.0.0.1:%d/api/v1/server", a.settings.HTTPPort)
	for i := 0; i < 600; i++ {
		if resp, err := http.Get(url); err == nil {
			resp.Body.Close()
			if err := a.OpenPlayer(); err != nil {
				a.log.Warn("player", "err", err)
			}
			return
		}
		time.Sleep(time.Second)
	}
}

func (a *App) shutdown(ctx context.Context) {
	a.log.Info("closing: shutting down")
	a.stopServer()
}

// --- bound to the frontend as window.go.main.App.* ---

func (a *App) GetSettings() Settings { return a.settings }

// SaveSettings persists and restarts the server with the new configuration.
func (a *App) SaveSettings(s Settings) error {
	cfg := s.config()
	if err := cfg.Validate(); err != nil {
		return err
	}
	a.settings = s
	if err := saveSettings(s); err != nil {
		return err
	}
	a.stopServer()
	a.startServer()
	return nil
}

func (a *App) GetStatus() Status {
	a.mu.Lock()
	defer a.mu.Unlock()
	st := Status{
		Running:   a.srv != nil,
		Error:     a.runErr,
		LANAddrs:  lanAddrs(a.settings.HTTPPort),
		Autostart: autostartEnabled(),
		Version:   server.Version,
		TSEnabled: a.settings.TSEnabled || a.settings.TSAuthKey != "",
		TSState:   "Off",

		FFmpegDownloading: a.ff.running,
		FFmpegError:       a.ff.err,
	}
	if a.ff.total > 0 {
		st.FFmpegProgress = float64(a.ff.done) / float64(a.ff.total)
	}
	if a.srv != nil {
		st.Scan = a.srv.ScanStatus()
		st.Encoder = a.srv.Encoder()
		st.Transcodes = a.srv.Transcodes()
		st.Peers = a.srv.Peers()
		st.HomeRows = a.srv.HomeRows()
		st.Upscalers = a.srv.Upscalers()
		st.Prep = a.srv.Prep()
		st.PrepEngine, st.PrepWhy = a.srv.PrepEngine()
		ts := a.srv.TailscaleInfo()
		st.TSState, st.TSDNS, st.TSIP, st.TSError = ts.State, ts.DNSName, ts.IP, ts.Error
		st.TSNeedsLogin = ts.State == "NeedsLogin" && ts.AuthURL != ""
	}
	return st
}

// TailscaleSignIn opens the Tailscale login page for this server's node.
func (a *App) TailscaleSignIn() {
	a.mu.Lock()
	srv := a.srv
	a.mu.Unlock()
	if srv == nil {
		return
	}
	if url := srv.TailscaleInfo().AuthURL; url != "" {
		runtime.BrowserOpenURL(a.ctx, url)
	}
}

func (a *App) SetAutostart(on bool) error { return setAutostart(on) }

// PS5Consoles lists the consoles this FLEX knows, with how an install on
// each is going.
func (a *App) PS5Consoles() []server.PS5Console {
	a.mu.Lock()
	srv := a.srv
	a.mu.Unlock()
	if srv == nil {
		return nil
	}
	return srv.PS5Consoles()
}

// InstallPS5App copies the FLEX app onto the PS5 at host (it runs in the
// background; PS5Consoles shows the progress).
func (a *App) InstallPS5App(host string) error {
	a.mu.Lock()
	srv := a.srv
	a.mu.Unlock()
	if srv == nil {
		return fmt.Errorf("the FLEX server isn't running")
	}
	return srv.InstallPS5App(host)
}

func (a *App) PickFolder(title string) (string, error) {
	return runtime.OpenDirectoryDialog(a.ctx, runtime.OpenDialogOptions{Title: title})
}

func (a *App) StartScan() bool {
	a.mu.Lock()
	defer a.mu.Unlock()
	return a.srv != nil && a.srv.Scan()
}

func (a *App) OpenLibrary() {
	runtime.BrowserOpenURL(a.ctx, fmt.Sprintf("http://localhost:%d", a.settings.HTTPPort))
}

// --- server lifecycle ---

func (a *App) startServer() {
	a.mu.Lock()
	defer a.mu.Unlock()
	a.runErr = ""
	// A PC set up from FLEX.exe alone has no FFmpeg yet: fetch it first (unless
	// the user pointed the settings at their own copy).
	cfg := a.settings.config()
	if cfg.Validate() == nil && !cfg.FFmpegAvailable() && server.CanDownloadFFmpeg() &&
		a.settings.FFmpeg == "" && a.settings.FFprobe == "" {
		if !a.ff.running {
			a.ff = ffmpegFetch{running: true}
			go a.fetchFFmpeg(cfg.DataDir)
		}
		return
	}
	srv, err := server.New(a.settings.config(), a.log, web.Files)
	if err != nil {
		a.runErr = err.Error()
		return
	}
	ctx, cancel := context.WithCancel(context.Background())
	a.srv, a.cancel = srv, cancel
	go func() {
		if err := srv.Run(ctx); err != nil {
			a.mu.Lock()
			a.runErr = err.Error()
			a.srv = nil
			a.mu.Unlock()
		}
	}()
}

// fetchFFmpeg downloads FFmpeg into the data dir, then starts the server.
func (a *App) fetchFFmpeg(dataDir string) {
	a.log.Info("ffmpeg: not found, downloading it", "to", dataDir)
	err := server.EnsureFFmpeg(context.Background(), dataDir, func(done, total int64) {
		a.mu.Lock()
		a.ff.done, a.ff.total = done, total
		a.mu.Unlock()
	})
	a.mu.Lock()
	a.ff.running = false
	if err != nil {
		a.ff.err = err.Error()
		a.runErr = "FFmpeg could not be downloaded: " + err.Error()
		a.mu.Unlock()
		a.log.Error("ffmpeg", "err", err)
		return
	}
	a.ff.err = ""
	a.mu.Unlock()
	a.log.Info("ffmpeg: ready")
	a.startServer()
}

func (a *App) stopServer() {
	a.mu.Lock()
	defer a.mu.Unlock()
	if a.cancel != nil {
		a.cancel()
	}
	a.srv, a.cancel = nil, nil
}

// --- settings persistence ---

func (s Settings) config() server.Config {
	return server.Config{
		Name: s.Name, Library: s.Library, TVLibrary: s.TVLibrary, DataDir: s.DataDir,
		HTTPPort: s.HTTPPort, DiscoveryPort: s.DiscoveryPort, TMDBKey: s.TMDBKey,
		AIProvider: s.AIProvider, AIKey: s.AIKey, AIModel: s.AIModel,
		FFmpeg: s.FFmpeg, FFprobe: s.FFprobe, Encoder: s.Encoder,
		TSEnabled: s.TSEnabled, TSAuthKey: s.TSAuthKey, TSHostname: s.TSHostname,
		PS5KeepLauncher: s.PS5KeepLauncher, NoPeers: !s.LinkServers,
		PrepEnabled: s.Prep, TopazDir: s.TopazDir, TopazModel: s.TopazModel,
	}
}

func settingsPath() string {
	dir, err := os.UserConfigDir()
	if err != nil {
		dir = "."
	}
	return filepath.Join(dir, "FLEX", "settings.json")
}

func defaultSettings() Settings {
	host, _ := os.Hostname()
	data, _ := os.UserConfigDir()
	return Settings{
		Name: host, DataDir: filepath.Join(data, "FLEX", "data"),
		HTTPPort: 8484, DiscoveryPort: 7555, Encoder: "auto", TSHostname: "flex",
		PS5KeepLauncher: true, LinkServers: true, Prep: true, TopazModel: "prob-3",
	}
}

func loadSettings() Settings {
	s := defaultSettings() // fields missing from an older settings.json keep these defaults
	b, err := os.ReadFile(settingsPath())
	if err == nil {
		json.Unmarshal(b, &s)
	}
	return s
}

func saveSettings(s Settings) error {
	p := settingsPath()
	if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
		return err
	}
	b, _ := json.MarshalIndent(s, "", "  ")
	return os.WriteFile(p, b, 0o600) // holds the TMDB key and Tailscale auth key
}

// lanAddrs lists the URLs a client on the same network can use, skipping
// virtual adapters (WSL, Hyper-V, Bluetooth) that only confuse the list.
func lanAddrs(port int) []string {
	var out []string
	ifaces, _ := net.Interfaces()
	for _, i := range ifaces {
		name := strings.ToLower(i.Name)
		if i.Flags&net.FlagUp == 0 || i.Flags&net.FlagLoopback != 0 ||
			strings.Contains(name, "vethernet") || strings.Contains(name, "bluetooth") || strings.Contains(name, "tailscale") {
			continue
		}
		addrs, _ := i.Addrs()
		for _, a := range addrs {
			if ipn, ok := a.(*net.IPNet); ok && ipn.IP.To4() != nil && !ipn.IP.IsLinkLocalUnicast() {
				out = append(out, fmt.Sprintf("http://%s:%d", ipn.IP, port))
			}
		}
	}
	return out
}
