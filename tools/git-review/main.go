// Git Review — локальный просмотр неопубликованных коммитов и рабочей копии.
package main

import (
	"context"
	"crypto/rand"
	"embed"
	"encoding/hex"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"time"
)

//go:embed web
var ui embed.FS

type app struct {
	repo    *repository
	mu      sync.RWMutex
	state   snapshot
	version uint64
	changed chan struct{}
	rescan  chan struct{}
	// Два последних открытых коммита, рабочая копия кэшируется отдельно.
	commits sync.Mutex
	recent  [2]struct {
		hash  string
		files []*file
	}
}

func (a *app) events(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "text/event-stream")
	for {
		a.mu.RLock()
		version, changed := a.version, a.changed
		a.mu.RUnlock()
		if _, err := fmt.Fprintf(w, "data: %d\n\n", version); err != nil {
			log.Printf("Клиент отключился: %v", err)
			return
		}
		w.(http.Flusher).Flush()
		select {
		case <-changed:
		case <-r.Context().Done():
			return
		}
	}
}

func (a *app) files(hash string) ([]*file, error) {
	a.mu.RLock()
	state := a.state
	a.mu.RUnlock()
	if hash == "" {
		return state.Files, nil
	}
	var c commit
	for _, candidate := range state.Commits {
		if candidate.Hash == hash {
			c = candidate
			break
		}
	}
	if c.Hash == "" {
		return nil, fmt.Errorf("коммит %q больше не входит в список", hash)
	}
	a.commits.Lock()
	defer a.commits.Unlock()
	for _, cached := range a.recent {
		if cached.hash == hash {
			return cached.files, nil
		}
	}
	start := time.Now()
	files, err := a.repo.committed(c)
	if err != nil {
		return nil, err
	}
	a.recent[1] = a.recent[0]
	a.recent[0].hash, a.recent[0].files = hash, files
	log.Printf("Коммит %.10s: %d файлов за %v", hash, len(files), time.Since(start).Round(time.Millisecond))
	return files, nil
}

func (a *app) api(w http.ResponseWriter, r *http.Request) error {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	switch r.URL.Path {
	case "events":
		a.events(w, r)
		return nil
	case "refresh":
		if r.Method != "POST" {
			return fmt.Errorf("обновление требует POST")
		}
		select {
		case a.rescan <- struct{}{}:
		default:
		}
		return json.NewEncoder(w).Encode(true)
	case "state":
		a.mu.RLock()
		s := a.state
		a.mu.RUnlock()
		return json.NewEncoder(w).Encode(s)
	case "files", "file":
		files, err := a.files(r.URL.Query().Get("commit"))
		if err != nil {
			return err
		}
		if r.URL.Path == "files" {
			return json.NewEncoder(w).Encode(files)
		}
		id := r.URL.Query().Get("id")
		for _, f := range files {
			if f.ID != id {
				continue
			}
			body := f.body
			if body == nil && f.Note == "" {
				batch := batch{repo: a.repo}
				defer batch.close()
				copy := file{Path: f.Path, spec: f.spec}
				if err := batch.read(&copy); err != nil {
					return err
				}
				body = copy.body
			}
			if body == nil {
				body = []byte("null")
			}
			_, err = w.Write(body)
			return err
		}
		return fmt.Errorf("список файлов изменился, обновите выбор")
	default:
		http.NotFound(w, r)
		return nil
	}
}

// Доступ только через локальный URL, переданный WebView. Ни пути на диске,
// ни команды Git из HTTP-запросов не принимаются.
func (a *app) handler(host, prefix string) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		path, ok := strings.CutPrefix(r.URL.Path, prefix)
		if !ok || r.Host != host || r.Header.Get("Sec-Fetch-Site") == "cross-site" ||
			r.Method != http.MethodGet && !(r.Method == http.MethodPost && path == "refresh") {
			http.NotFound(w, r)
			return
		}
		w.Header().Set("Cache-Control", "no-store")
		w.Header().Set("X-Content-Type-Options", "nosniff")
		w.Header().Set("Referrer-Policy", "no-referrer")
		w.Header().Set("Content-Security-Policy", "default-src 'self'; style-src 'self' 'unsafe-inline'; font-src 'self' data:; img-src 'self' data:; frame-ancestors 'none'; base-uri 'none'")
		r.URL.Path = path
		typ := map[string]string{"": "text/html", "app.js": "text/javascript", "monaco.js": "text/javascript", "monaco.css": "text/css", "licenses.txt": "text/plain"}[path]
		if typ != "" {
			if path == "" {
				path = "review.html"
			}
			w.Header().Set("Content-Type", typ+"; charset=utf-8")
			if strings.HasPrefix(path, "monaco.") || path == "licenses.txt" {
				path += ".gz"
				w.Header().Set("Content-Encoding", "gzip")
				w.Header().Set("Cache-Control", "private, max-age=86400")
			}
			data, err := ui.Open("web/" + path)
			if err != nil {
				log.Printf("Ресурс %s: %v", path, err)
				http.Error(w, "Запустите build.py", 500)
				return
			}
			defer data.Close()
			if _, err := io.Copy(w, data); err != nil {
				log.Printf("Отправка интерфейса: %v", err)
			}
			return
		}
		if err := a.api(w, r); err != nil {
			log.Printf("Запрос %q: %v", path, err)
			http.Error(w, err.Error(), http.StatusConflict)
		}
	}
}

func run() error {
	maxSize := flag.Int64("max-mib", 8, "максимальный размер каждой версии файла в МиБ")
	flag.Usage = func() {
		fmt.Fprintln(os.Stderr, "git-review [параметры] [каталог репозитория или файл.md]")
		flag.PrintDefaults()
	}
	flag.Parse()
	if flag.NArg() > 1 || *maxSize < 1 || *maxSize > 1024 {
		flag.Usage()
		return fmt.Errorf("неверные параметры")
	}
	dir := "."
	if flag.NArg() == 1 {
		dir = flag.Arg(0)
	}
	repo, err := openInput(dir, *maxSize<<20)
	if err != nil {
		return err
	}
	defer repo.root.Close()
	listener, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		return err
	}
	defer listener.Close()
	a := &app{repo: repo, changed: make(chan struct{}), rescan: make(chan struct{}, 1)}
	var key [16]byte
	if _, err := rand.Read(key[:]); err != nil {
		return err
	}
	host, prefix := listener.Addr().String(), "/"+hex.EncodeToString(key[:])+"/"
	url := "http://" + host + prefix
	server := &http.Server{Handler: a.handler(host, prefix), ReadHeaderTimeout: 5 * time.Second}
	input := filepath.Join(repo.dir, repo.single)
	log.Printf("Git Review · %s · системный WebView", input)
	ctx, stop := context.WithCancel(context.Background())
	done := make(chan struct{})
	go func() { defer close(done); a.watch(ctx) }()
	go func() {
		if err := server.Serve(listener); err != http.ErrServerClosed {
			log.Printf("Сервер WebView: %v", err)
		}
	}()
	err = runWindow(filepath.Base(input)+" · Git Review", url)
	stop()
	if closeErr := server.Close(); closeErr != nil {
		log.Printf("Остановка сервера: %v", closeErr)
	}
	<-done
	log.Print("Git Review остановлен")
	return err
}

func main() {
	runtime.LockOSThread()
	if err := run(); err != nil {
		log.Print(err)
		showStartupError(err)
		os.Exit(1)
	}
}
