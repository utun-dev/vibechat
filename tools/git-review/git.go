package main

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"sync/atomic"
	"time"
)

// Клиент выбирает файл по ID из готовой выборки. Пути берём из Git или аргумента запуска.
type entry struct {
	path, previous, status   string
	old, new                 string
	work, deleted, submodule bool
	mtime, size              int64
	mode                     os.FileMode
}

type commit struct {
	Hash   string `json:"hash"`
	Parent string `json:"parent"`
	Title  string `json:"title"`
	Body   string `json:"body"`
	Time   int64  `json:"time"`
}
type snapshot struct {
	Repo       string   `json:"repo"`
	Standalone bool     `json:"standalone,omitempty"`
	Head       string   `json:"head"`
	Branch     string   `json:"branch"`
	Upstream   string   `json:"upstream"`
	Commits    []commit `json:"commits"`
	Files      []*file  `json:"files"`
	Monitor    string   `json:"monitor"`
	Error      string   `json:"error,omitempty"`
}

type repository struct {
	dir, gitDir, commonDir string
	single                 string // Имя документа при запуске с путём к Markdown.
	root                   *os.Root
	limit                  int64
	serial                 atomic.Uint64
}

func command(ctx context.Context, dir string, args ...string) *exec.Cmd {
	cmd := exec.CommandContext(ctx, "git", append([]string{"--no-optional-locks", "--no-pager", "-c", "color.ui=false"}, args...)...)
	cmd.Dir = dir
	configureGit(cmd)
	cmd.Env = append(os.Environ(), "GIT_TERMINAL_PROMPT=0", "GIT_NO_LAZY_FETCH=1", "GIT_OPTIONAL_LOCKS=0")
	return cmd
}

func git(dir string, args ...string) (string, error) {
	ctx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
	defer cancel()
	cmd := command(ctx, dir, args...)
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	out, err := cmd.Output()
	if err != nil {
		return "", fmt.Errorf("git %s: %w %s", args[0], err, strings.TrimSpace(stderr.String()))
	}
	if stderr.Len() > 0 {
		log.Printf("git %s: %s", args[0], strings.TrimSpace(stderr.String()))
	}
	return string(out), nil
}

func openInput(path string, limit int64) (*repository, error) {
	if language(path) != "markdown" {
		return openRepository(path, limit)
	}
	info, err := os.Stat(path)
	if err != nil {
		return nil, err
	}
	if info.IsDir() {
		return openRepository(path, limit)
	}
	if !info.Mode().IsRegular() {
		return nil, fmt.Errorf("ожидался файл Markdown: %q", path)
	}
	absolute, err := filepath.Abs(path)
	if err != nil {
		return nil, err
	}
	dir := filepath.Dir(absolute)
	root, err := os.OpenRoot(dir)
	if err != nil {
		return nil, err
	}
	return &repository{dir: dir, single: filepath.Base(absolute), root: root, limit: limit}, nil
}

func openRepository(dir string, limit int64) (*repository, error) {
	out, err := git(dir, "rev-parse", "--path-format=absolute", "--show-toplevel", "--git-dir", "--git-common-dir")
	if err != nil {
		return nil, err
	}
	paths := strings.Split(strings.TrimSuffix(out, "\n"), "\n")
	if len(paths) != 3 {
		return nil, fmt.Errorf("не удалось определить рабочую папку Git: %q", out)
	}
	for i, p := range paths {
		paths[i] = filepath.Clean(strings.TrimSuffix(p, "\r"))
	}
	root, err := os.OpenRoot(paths[0])
	if err != nil {
		return nil, err
	}
	return &repository{dir: paths[0], gitDir: paths[1], commonDir: paths[2], root: root, limit: limit}, nil
}

func records(s string) []string {
	if s == "" {
		return nil
	}
	return strings.Split(strings.TrimSuffix(s, "\x00"), "\x00")
}

// porcelain v2 даёт HEAD и единый список индекса и рабочей копии без разбора кавычек в именах.
func (r *repository) status() (snapshot, []entry, error) {
	state := snapshot{Repo: filepath.Base(r.dir), Commits: []commit{}}
	if r.single != "" {
		state.Standalone = true
		info, err := r.root.Stat(r.single)
		if err != nil {
			return state, nil, err
		}
		e := entry{path: r.single, work: true, mtime: info.ModTime().UnixNano(), size: info.Size(), mode: info.Mode()}
		return state, []entry{e}, nil
	}
	out, err := git(r.dir, "status", "--porcelain=v2", "--branch", "--no-ahead-behind", "--untracked-files=all", "--renames", "-z")
	if err != nil {
		return state, nil, err
	}
	fields := records(out)
	byPath := map[string]entry{}
	for i := 0; i < len(fields); i++ {
		line := fields[i]
		if strings.HasPrefix(line, "# ") {
			k, v, _ := strings.Cut(line[2:], " ")
			switch k {
			case "branch.oid":
				if v != "(initial)" {
					state.Head = v
				}
			case "branch.head":
				state.Branch = v
			case "branch.upstream":
				state.Upstream = v
			}
			continue
		}
		var e entry
		e.work = true
		switch line[0] {
		case '?':
			e.path = line[2:]
			e.status = "?"
		case '1', '2', 'u':
			n := map[byte]int{'1': 9, '2': 10, 'u': 11}[line[0]]
			f := strings.SplitN(line, " ", n)
			if len(f) != n {
				return state, nil, fmt.Errorf("некорректная запись git status: %q", line)
			}
			e.path = f[n-1]
			e.status = strings.Trim(f[1], ".")
			e.submodule = f[2][0] == 'S'
			e.deleted = f[5] == "000000"
			e.old = f[6]
			if line[0] == 'u' {
				e.status = "U"
				e.old = f[8]
				e.deleted = f[6] == "000000"
			}
			if line[0] == '2' {
				i++
				if i >= len(fields) {
					return state, nil, errors.New("нет исходного пути переименования")
				}
				e.previous = fields[i]
			}
		default:
			continue
		}
		// После git rm --cached тот же путь бывает одновременно удалённым и неотслеживаемым.
		if prev, ok := byPath[e.path]; ok && (prev.status == "?" || e.status == "?") {
			if e.status == "?" {
				e = prev
			}
			e.deleted = false
			e.status = "M"
		}
		byPath[e.path] = e
	}
	entries := make([]entry, 0, len(byPath))
	for _, e := range byPath {
		if !e.deleted && !e.submodule {
			info, err := r.root.Lstat(filepath.FromSlash(e.path))
			if err == nil {
				e.mtime = info.ModTime().UnixNano()
				e.size = info.Size()
				e.mode = info.Mode()
			} else if !os.IsNotExist(err) {
				log.Printf("stat %q: %v", e.path, err)
			}
		}
		entries = append(entries, e)
	}
	slices.SortFunc(entries, func(a, b entry) int { return strings.Compare(a.path, b.path) })
	return state, entries, nil
}

func (r *repository) history(s *snapshot) error {
	if s.Head == "" {
		return nil
	}
	args := []string{"log", "--no-decorate", "--no-show-signature", "--no-notes", "-z", "--format=%H%x00%P%x00%s%x00%b%x00%at", s.Head}
	if s.Upstream != "" {
		if _, err := git(r.dir, "rev-parse", "--verify", "@{upstream}"); err != nil {
			log.Printf("Нет ветки %q: %v, сравниваем со всеми удалёнными ветками", s.Upstream, err)
			s.Upstream = ""
		}
	}
	if s.Upstream != "" {
		args = append(args, "^@{upstream}")
	} else {
		args = append(args, "--not", "--remotes")
	}
	out, err := git(r.dir, append(args, "--")...)
	if err != nil {
		return err
	}
	f := records(out)
	if len(f)%5 != 0 {
		return errors.New("неполная запись git log")
	}
	for len(f) > 0 {
		parent, _, _ := strings.Cut(f[1], " ")
		at, err := strconv.ParseInt(f[4], 10, 64)
		if err != nil {
			return err
		}
		s.Commits = append(s.Commits, commit{f[0], parent, f[2], strings.TrimSpace(f[3]), at})
		f = f[5:]
	}
	return nil
}

func (r *repository) committed(c commit) ([]*file, error) {
	args := []string{"diff-tree", "--root", "--no-commit-id", "-r", "--raw", "--no-abbrev", "-M", "-z"}
	if c.Parent != "" {
		args = append(args, c.Parent)
	}
	out, err := git(r.dir, append(args, c.Hash, "--")...)
	if err != nil {
		return nil, err
	}
	fields := records(out)
	var entries []entry
	for len(fields) > 0 {
		meta := strings.Fields(fields[0])
		if len(meta) != 5 || len(fields) < 2 {
			return nil, fmt.Errorf("неполная запись diff-tree: %q", fields[0])
		}
		e := entry{old: meta[2], new: meta[3], status: meta[4][:1], path: fields[1], submodule: meta[0] == ":160000" || meta[1] == "160000"}
		fields = fields[2:]
		if e.status == "R" || e.status == "C" {
			if len(fields) == 0 {
				return nil, errors.New("нет нового пути в diff-tree")
			}
			e.previous, e.path = e.path, fields[0]
			fields = fields[1:]
		}
		entries = append(entries, e)
	}
	files := r.files(entries, nil, nil)
	// После вытеснения коммита из кэша открытая вкладка сохраняет те же ID.
	for i, f := range files {
		f.ID = strconv.Itoa(i + 1)
	}
	return files, nil
}

// На весь набор файлов нужен один git cat-file. Объекты с диска запрашиваются
// только для изменившихся путей. Заголовок проверяем до выделения памяти.
type batch struct {
	repo   *repository
	cmd    *exec.Cmd
	input  io.WriteCloser
	output *bufio.Reader
	cancel context.CancelFunc
}

func (b *batch) start() error {
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Minute)
	b.cancel = cancel
	cmd := command(ctx, b.repo.dir, "cat-file", "--batch")
	cmd.Stderr = os.Stderr
	input, err := cmd.StdinPipe()
	if err != nil {
		return err
	}
	output, err := cmd.StdoutPipe()
	if err != nil {
		return err
	}
	if err = cmd.Start(); err != nil {
		return err
	}
	b.cmd, b.input, b.output = cmd, input, bufio.NewReader(output)
	return nil
}

func (b *batch) close() {
	if b.cmd != nil {
		b.input.Close()
		if err := b.cmd.Wait(); err != nil && b.cmd.ProcessState.ExitCode() != -1 {
			log.Printf("git cat-file: %v", err)
		}
		b.cmd = nil
	}
	if b.cancel != nil {
		b.cancel()
	}
}

func (b *batch) blob(hash string) ([]byte, error) {
	if strings.Trim(hash, "0") == "" {
		return nil, nil
	}
	if b.cmd == nil {
		if err := b.start(); err != nil {
			b.close()
			return nil, err
		}
	}
	if _, err := io.WriteString(b.input, hash+"\n"); err != nil {
		return nil, err
	}
	head, err := b.output.ReadString('\n')
	if err != nil {
		return nil, err
	}
	fields := strings.Fields(head)
	if len(fields) != 3 || fields[0] != hash || fields[1] != "blob" {
		return nil, fmt.Errorf("git cat-file: %s", strings.TrimSpace(head))
	}
	n, err := strconv.ParseInt(fields[2], 10, 64)
	if err != nil || n < 0 {
		return nil, fmt.Errorf("некорректная длина blob %q", fields[2])
	}
	if n > b.repo.limit {
		b.cancel()
		b.close()
		return nil, b.repo.tooBig()
	}
	p := make([]byte, n+1)
	if _, err := io.ReadFull(b.output, p); err != nil {
		return nil, err
	}
	if p[n] != '\n' {
		return nil, errors.New("нарушена граница записи git cat-file")
	}
	return p[:n], nil
}

func (r *repository) tooBig() error {
	return fmt.Errorf("файл больше %d МиБ, для просмотра увеличьте -max-mib", r.limit>>20)
}

func (r *repository) working(e entry) ([]byte, error) {
	if e.deleted {
		return nil, nil
	}
	path := filepath.FromSlash(e.path)
	if e.mode&os.ModeSymlink != 0 {
		to, err := r.root.Readlink(path)
		return []byte(to), err
	}
	if !e.mode.IsRegular() {
		return nil, errors.New("необычный тип файла")
	}
	if e.size > r.limit {
		return nil, r.tooBig()
	}
	f, err := r.root.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	data, err := io.ReadAll(io.LimitReader(f, r.limit+1))
	if int64(len(data)) > r.limit {
		return nil, r.tooBig()
	}
	return data, err
}

func (b *batch) read(f *file) error {
	e := f.spec
	if e.submodule {
		f.Note = "Изменена ссылка на подмодуль Git"
		return nil
	}
	old, err := b.blob(e.old)
	if err != nil {
		return err
	}
	var next []byte
	if e.work {
		next, err = b.repo.working(e)
	} else {
		next, err = b.blob(e.new)
	}
	if err != nil {
		return err
	}
	doc, err := f.analyze([2][]byte{old, next})
	if err != nil || doc == nil {
		return err
	}
	if b.repo.single != "" {
		// Используем только правую колонку без отметок о добавлении строк.
		f.Change = ""
		f.Stats = counts{}
		for i := range doc.Rows {
			doc.Rows[i][2] = 0
		}
	} else if f.Stats[0] == [2]int{} {
		f.Note = "Содержимое совпадает или файл пуст"
		if f.EOL[0] != f.EOL[1] {
			f.Note = "Изменены окончания строк"
		}
	}
	f.body, err = json.Marshal(doc)
	return err
}

// Наличие версий надёжнее счётчиков строк. У пустых и двоичных файлов
// они нулевые. Переименование сохраняет обе версии.
func (e entry) change() string {
	before := strings.Trim(e.old, "0") != ""
	after := !e.deleted
	if !e.work {
		after = strings.Trim(e.new, "0") != ""
	}
	if e.status != "U" && before != after {
		if after {
			return "added"
		}
		return "deleted"
	}
	return ""
}

func (r *repository) files(entries []entry, previous []*file, dirty map[string]bool) []*file {
	before := make(map[entry]*file, len(previous))
	for _, f := range previous {
		before[f.spec] = f
	}
	batch := batch{repo: r}
	defer batch.close()
	result := make([]*file, 0, len(entries))
	retained := 0
	for _, e := range entries {
		if old := before[e]; old != nil && !dirty[e.path] {
			result = append(result, old)
			retained += len(old.body)
			continue
		}
		f := &file{Path: e.path, Previous: e.previous, Status: e.status, Change: e.change(),
			ID: strconv.FormatUint(r.serial.Add(1), 10), spec: e}
		if err := batch.read(f); err != nil {
			log.Printf("Не удалось прочитать %q: %v", e.path, err)
			f.Note = err.Error()
		}
		if retained+len(f.body) > 16<<20 {
			f.body = nil
		} else {
			retained += len(f.body)
		}
		result = append(result, f)
	}
	return result
}
