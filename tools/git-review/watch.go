package main

import (
	"context"
	"errors"
	"io/fs"
	"log"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"time"

	"github.com/fsnotify/fsnotify"
)

// Наблюдаем каталоги Git и рабочей копии. Для Linux это inotify, для Windows — ReadDirectoryChangesW.
// Не обходим каталоги сборок, объекты Git и другие игнорируемые деревья.
type monitor struct {
	r       *repository
	watcher *fsnotify.Watcher
	known   map[string]bool
	mode    string
}

func (m *monitor) install() {
	m.mode = "poll"
	if m.watcher == nil {
		return
	}
	r := m.r
	if r.single != "" {
		// Наблюдаем папку, чтобы не потерять файл при сохранении через rename.
		if err := m.watcher.Add(r.dir); err != nil {
			log.Printf("Наблюдение за %q: %v, включена резервная проверка", r.single, err)
			return
		}
		m.mode = "watch"
		return
	}
	files, err := git(r.dir, "ls-files", "-z", "--cached", "--others", "--exclude-standard")
	if err != nil {
		log.Printf("Список каталогов: %v, используем резервную проверку", err)
		return
	}
	needed := map[string]bool{r.dir: true, r.gitDir: true, r.commonDir: true}
	m.known = map[string]bool{}
	for _, path := range records(files) {
		full := filepath.Join(r.dir, filepath.FromSlash(path))
		m.known[full] = true
		for d := filepath.Dir(full); !needed[d]; d = filepath.Dir(d) {
			needed[d] = true
		}
	}
	// Git не хранит пустые папки. Включаем их и каталоги, где пока
	// были только игнорируемые файлы, чтобы заметить первое сохранение.
	extra, err := git(r.dir, "ls-files", "-z", "--others", "--directory", "--exclude-standard")
	if err != nil {
		log.Printf("Список новых каталогов: %v, используем резервную проверку", err)
		return
	}
	for _, path := range records(extra) {
		if strings.HasSuffix(path, "/") {
			needed[filepath.Join(r.dir, filepath.FromSlash(path))] = true
		}
	}
	refs := filepath.Join(r.commonDir, "refs")
	if err := filepath.WalkDir(refs, func(path string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if d.IsDir() {
			needed[path] = true
		}
		return nil
	}); err != nil {
		log.Printf("Наблюдение за ветками: %v", err)
	}
	for _, path := range m.watcher.WatchList() {
		if needed[path] {
			delete(needed, path)
			continue
		}
		if err := m.watcher.Remove(path); err != nil {
			log.Printf("Снятие наблюдения %q: %v", path, err)
		}
	}
	m.mode = "watch"
	for path := range needed {
		if err := m.watcher.Add(path); err != nil {
			if errors.Is(err, fs.ErrNotExist) {
				continue // Каталог мог исчезнуть вместе с последним отслеживаемым файлом.
			}
			log.Printf("Не удалось наблюдать за %q: %v, включена резервная проверка", path, err)
			m.mode = "poll"
			break
		}
	}
}

// Атомарное сохранение редактором заменяет файл через rename. Перечитывать
// историю и устанавливать заново все наблюдатели в этом случае незачем.
type changes uint8

const (
	workChanged changes = 1 << iota
	dirsChanged
	refsChanged
	checkAll = workChanged | dirsChanged | refsChanged
)

func (m *monitor) event(ev fsnotify.Event, dirty map[string]bool) changes {
	name := filepath.Clean(ev.Name)
	base := filepath.Base(name)
	if m.r.single != "" {
		if base != m.r.single {
			return 0
		}
		dirty[base] = true
		return workChanged
	}
	parent := filepath.Dir(name)
	if parent == m.r.gitDir || parent == m.r.commonDir {
		switch base {
		case "HEAD", "config", "packed-refs", "refs":
			return checkAll
		case "index":
			return workChanged
		}
		return 0
	}
	if strings.HasPrefix(name, filepath.Join(m.r.commonDir, "refs")+string(filepath.Separator)) {
		if strings.HasSuffix(base, ".lock") {
			return 0
		}
		return checkAll
	}
	structure := ev.Has(fsnotify.Create) || ev.Has(fsnotify.Rename) || ev.Has(fsnotify.Remove)
	if !structure && !m.known[name] && base != ".gitignore" {
		return 0
	}
	if path, err := filepath.Rel(m.r.dir, name); err == nil {
		dirty[filepath.ToSlash(path)] = true
	}
	if base == ".gitignore" {
		return dirsChanged
	}
	if ev.Has(fsnotify.Create) {
		info, err := os.Lstat(name)
		if err != nil && !errors.Is(err, fs.ErrNotExist) {
			log.Printf("Тип нового пути %q: %v", name, err)
			return dirsChanged
		}
		if info != nil && info.IsDir() {
			return dirsChanged
		}
	}
	return workChanged
}

// Обработка изменений последовательна. На серию событий — один git status после паузы,
// при непрерывной записи — не чаще одного раза за две секунды.
func (a *app) watch(ctx context.Context) {
	watcher, err := fsnotify.NewWatcher()
	if err != nil {
		log.Printf("Уведомления файловой системы недоступны: %v", err)
	}
	m := monitor{r: a.repo, watcher: watcher}
	var events <-chan fsnotify.Event
	var failures <-chan error
	if watcher != nil {
		defer watcher.Close()
		events, failures = watcher.Events, watcher.Errors
	}
	var tick <-chan time.Time
	debounce := time.NewTimer(time.Hour)
	defer debounce.Stop()
	var first time.Time
	dirty := map[string]bool{}
	pending := checkAll
	for {
		if pending&dirsChanged != 0 {
			m.install()
			if m.mode == "watch" {
				tick = time.After(60 * time.Second)
			} else {
				tick = time.After(4 * time.Second)
			}
		}
		a.refresh(dirty, pending&refsChanged != 0, &m)
		clear(dirty)
		first = time.Time{}
		debounce.Stop()
		pending = 0
	wait:
		for {
			select {
			case <-ctx.Done():
				return
			case <-tick:
				pending = checkAll
				break wait
			case <-a.rescan:
				pending = checkAll
				break wait
			case err, ok := <-failures:
				if !ok {
					failures = nil
					continue
				}
				log.Printf("Ошибка уведомлений: %v, перечитываем состояние Git", err)
				pending = checkAll
				break wait
			case ev, ok := <-events:
				if !ok {
					events = nil
					m.watcher = nil
					pending = checkAll
					break wait
				}
				flags := m.event(ev, dirty)
				if flags == 0 {
					continue
				}
				pending |= flags
				now := time.Now()
				if first.IsZero() {
					first = now
				}
				if now.Sub(first) >= 2*time.Second {
					break wait
				}
				debounce.Reset(300 * time.Millisecond)
			case <-debounce.C:
				break wait
			}
		}
	}
}

// При неизменных метаданных исходники и дерево функций берутся из предыдущего снимка.
func (a *app) refresh(dirty map[string]bool, refs bool, m *monitor) {
	start := time.Now()
	a.mu.RLock()
	prev := a.state
	a.mu.RUnlock()
	next, entries, err := a.repo.status()
	if err == nil {
		if refs || prev.Error != "" || prev.Head != next.Head || prev.Upstream != next.Upstream {
			err = a.repo.history(&next)
		} else {
			next.Commits = prev.Commits
		}
	}
	if err != nil {
		log.Printf("Ошибка обновления: %v", err)
		next = prev
		next.Error = err.Error()
	} else {
		next.Files = a.repo.files(entries, prev.Files, dirty)
		// Первая запись нового файла даёт Create, последующие — только Write.
		// Получаем от Git только неигнорируемые пути.
		if m.known != nil {
			for _, e := range entries {
				m.known[filepath.Join(m.r.dir, filepath.FromSlash(e.path))] = true
			}
		}
	}
	next.Monitor = m.mode
	if next.Head == prev.Head && next.Branch == prev.Branch && next.Upstream == prev.Upstream &&
		next.Monitor == prev.Monitor && next.Error == prev.Error && slices.Equal(next.Files, prev.Files) && slices.Equal(next.Commits, prev.Commits) {
		return
	}
	a.mu.Lock()
	a.state = next
	a.version++
	close(a.changed)
	a.changed = make(chan struct{})
	a.mu.Unlock()
	elapsed := time.Since(start).Round(time.Millisecond)
	if a.repo.single != "" {
		log.Printf("Markdown %s: %s, %v", a.repo.single, m.mode, elapsed)
	} else {
		log.Printf("Git %s: %d локальных файлов, %d коммитов, %s, %v", next.Branch, len(next.Files), len(next.Commits), m.mode, elapsed)
	}
}
