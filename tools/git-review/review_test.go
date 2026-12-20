package main

import (
	"context"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"
	"time"
)

func compare(t *testing.T, path, old, next string) *file {
	t.Helper()
	f := &file{Path: path}
	doc, err := f.analyze([2][]byte{[]byte(old), []byte(next)})
	if err != nil || doc == nil {
		t.Fatalf("analyze %s: %v, %s", path, err, f.Note)
	}
	for side, lines := range doc.Lines {
		n := 0
		for _, row := range doc.Rows {
			if row[side] == 0 {
				continue
			}
			n++
			if row[side] != n {
				t.Fatalf("Нарушена нумерация стороны %d, строка %d: %v", side, n, row)
			}
		}
		if n != len(lines) {
			t.Fatalf("Потеряны строки на стороне %d", side)
		}
	}
	return f
}

func TestFormatting(t *testing.T) {
	for _, tt := range []struct {
		name, path, old, next string
		raw, filtered         [2]int
	}{
		{"braces", "a.c", "int f(){\n if(x){\n x(); } else {\n y(); }\n}\n",
			"int f() \n{\n if ( x )\n {\n x();\n }\n else\n {\n y();\n }\n}\n", [2]int{4, 10}, [2]int{}},
		{"inline", "a.cpp", "int f(int n) { return n+1; }", "int f( int n ){return n + 1;}", [2]int{1, 1}, [2]int{}},
		{"tokens", "a.c", "a = b + ++c;", "a = b++ + c;", [2]int{1, 1}, [2]int{1, 1}},
		{"string", "a.c", `char *s = "a b";`, `char *s = "ab";`, [2]int{1, 1}, [2]int{1, 1}},
		{"comment", "a.h", "// old {", "// old  {", [2]int{1, 1}, [2]int{1, 1}},
		{"raw", "a.hpp", `auto s = R"(a b)";`, `auto s = R"(ab)";`, [2]int{1, 1}, [2]int{1, 1}},
		{"macro", "a.h", "#define F (x)", "#define F(x)", [2]int{1, 1}, [2]int{1, 1}},
		{"plain", "b.txt", "foo  bar", "foo bar", [2]int{1, 1}, [2]int{1, 1}},
		{"mixed", "b.c", "if (x) {\n a();\n}\n", "if(x)\n{\n b();\n}\n", [2]int{2, 3}, [2]int{1, 1}},
		{"crlf", "b.c", "a();\r\n", "a();\n", [2]int{}, [2]int{}},
		{"eof", "a.c", "a();\n", "a();", [2]int{1, 1}, [2]int{1, 1}},
		{"create", "a.c", "", "a();\n", [2]int{0, 1}, [2]int{0, 1}},
		{"delete", "a.c", "a();\n", "", [2]int{1, 0}, [2]int{1, 0}},
	} {
		t.Run(tt.name, func(t *testing.T) {
			f := compare(t, tt.path, tt.old, tt.next)
			if f.Stats[0] != tt.raw || f.Stats[skipFormat] != tt.filtered {
				t.Errorf("Счётчики %v, ожидаем %v", f.Stats, counts{tt.raw, tt.filtered})
			}
		})
	}
}

func TestMarkdown(t *testing.T) {
	// Два пробела в конце строки в Markdown означают разрыв строки.
	old := "# Header\nText  \n```c\nint f(){return 1;} // old\n```\n"
	next := "# Header\nText\n```c\nint f() { return 1; } // new\n```\n"
	for _, path := range []string{"README.md", "doc/Notes.MD", "guide.markdown", "a.mdown", "a.mkd"} {
		f := compare(t, path, old, next)
		if f.Lang != "markdown" || len(f.Functions) != 0 {
			t.Errorf("Неверное распознавание Markdown: %s", path)
		}
		for _, stat := range f.Stats {
			if stat != [2]int{2, 2} {
				t.Errorf("Фильтры C/C++ изменили статистику %s: %v", path, f.Stats)
			}
		}
	}
}

func TestStandaloneMarkdown(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "документ.MD")
	if err := os.WriteFile(path, []byte("# Notes\n\nОписание\n"), 0600); err != nil {
		t.Fatal(err)
	}
	t.Setenv("PATH", dir) // Для самостоятельного просмотра Git не требуется.
	r, err := openInput(path, 8<<20)
	if err != nil {
		t.Fatal(err)
	}
	defer r.root.Close()
	s, entries, err := r.status()
	if err != nil || !s.Standalone || len(entries) != 1 {
		t.Fatalf("Открытие Markdown: %+v, %v", s, err)
	}
	f := r.files(entries, nil, nil)[0]
	if f.Change != "" || f.Lang != "markdown" || f.Stats != (counts{}) || f.Note != "" {
		t.Fatalf("Статус отдельного файла: %+v", f)
	}
	var doc document
	if err := json.Unmarshal(f.body, &doc); err != nil {
		t.Fatal(err)
	}
	if len(doc.Rows) != 3 || doc.Rows[2] != (row{0, 3, 0}) || doc.Lines[1][2] != "Описание" {
		t.Errorf("Содержимое документа: %+v", doc)
	}
}

func TestLargeDiff(t *testing.T) {
	var a, b strings.Builder
	for i := 0; i < 250; i++ {
		fmt.Fprintf(&a, "v%d = 0;\nkeep%d();\n", i, i)
		fmt.Fprintf(&b, "v%d = 1;\nkeep%d();\n", i, i)
	}
	f := compare(t, "a.c", a.String(), b.String())
	for _, pair := range f.Stats {
		if pair != [2]int{250, 250} {
			t.Errorf("Много раздельных изменений, счётчики %v", f.Stats)
		}
	}
}

func TestCommentFilter(t *testing.T) {
	both := [2]int{1, 1}
	for _, tt := range []struct {
		name, old, next string
		comments, both  [2]int
	}{
		{"line", "int a; // old\n", "int a; // new\n", [2]int{}, [2]int{}},
		{"inline", "int f(){return 1;}", "int f(){return /* changed */ 1;}", [2]int{}, [2]int{}},
		{"block", "/* old\n\n   note */\nint x;\n", "// new\nint x;\n", [2]int{}, [2]int{}},
		{"added", "int a;\n", "// a\nint a;\n", [2]int{}, [2]int{}},
		{"removed", "// a\nint a;\n", "int a;\n", [2]int{}, [2]int{}},
		{"formatAndComment", "int a=1; // a\n", "int a = 1; // b\n", both, [2]int{}},
		{"changedCode", "int a=1; // a\n", "int a=2; // b\n", both, both},
		{"tokens", "int/**/x;", "intx;", both, both},
		{"quote", `auto s = "// old";`, `auto s = "// new";`, both, both},
		{"raw", `auto s=R"(/* one */)";`, `auto s=R"(/* two */)";`, both, both},
		{"macro", "#define X 3 // old\n", "#define X 3 // new\n", [2]int{}, [2]int{}},
		{"macroText", `#define URL "http://first"`, `#define URL "http://second"`, both, both},
		{"disable", "    start();\n", "    // start();\n", [2]int{1, 0}, [2]int{1, 0}},
		{"disableBlock", "int a;\n", "/*\nint a;\n*/\n", [2]int{1, 0}, [2]int{1, 0}},
		{"enableBlock", "/*\nint a;\n*/\n", "int a;\n", [2]int{0, 1}, [2]int{0, 1}},
		{"commentEOF", "", "// only", [2]int{}, [2]int{}},
	} {
		t.Run(tt.name, func(t *testing.T) {
			f := compare(t, "a.cpp", tt.old, tt.next)
			if f.Stats[0] == [2]int{} || f.Stats[skipComments] != tt.comments || f.Stats[skipBoth] != tt.both {
				t.Errorf("Счётчики %v, при исключении комментариев ожидались %v и %v", f.Stats, tt.comments, tt.both)
			}
		})
	}
	if f := compare(t, "a.txt", "// old", "// new"); f.Stats[skipBoth] != both {
		t.Fatal("Фильтр применён к обычному тексту")
	}
	f := compare(t, "a.c", "// old\nint f(){return 1;}\n", "// new\nint f(){return 1;}\n")
	if len(f.Functions) != 1 || f.Functions[0].Stats[skipComments] != [2]int{} || f.Functions[0].Stats[skipFormat] != both {
		t.Errorf("Неверные счётчики комментария к функции: %+v", f.Functions)
	}
}

func TestFunctionChange(t *testing.T) {
	old := "int gone() { return 1; }\nint stay(int x) { return x; }\n"
	next := "int fresh() { return 2; }\nint stay(long x) { return 2*x; }\n"
	f := compare(t, "b.cpp", old, next)
	if len(f.Functions) != 3 {
		t.Fatalf("Ожидались две разные функции и одна изменённая: %v", f.Functions)
	}
	for _, fn := range f.Functions {
		want := map[string]string{"gone": "deleted", "fresh": "added", "stay": ""}[fn.Name]
		delta := map[string][2]int{"gone": {1, 0}, "fresh": {0, 1}, "stay": {1, 1}}[fn.Name]
		if fn.Change != want || fn.Stats[skipBoth] != delta {
			t.Errorf("Неверный статус или счётчик: %+v", fn)
		}
	}
	code := "int f(int x) {return 1;}\n"
	f = compare(t, "b.cpp", code, "int f(char x) {return 2;}\n"+code)
	if len(f.Functions) != 2 || f.Functions[0].Change != "added" || f.Functions[1].Change != "" {
		t.Error("Не распознана новая перегрузка")
	}
	f = compare(t, "b.cpp", "struct A { void run(){} };", "struct B { void run(){} };")
	if len(f.Functions) != 2 {
		t.Error("Методы разных классов ошибочно объединены")
	}
}

func TestAdjacentFunctions(t *testing.T) {
	first := "int volume(int n) {\n    return n * 2;\n}\n"
	second := "int mix(int l, int r) {\n    return (l+r)/2;\n}\n"
	next := strings.Replace(first, "n * 2", "n*2", 1) + "\n// mixing\n" + second
	f := compare(t, "a.cpp", first, next)
	if len(f.Functions) != 2 || f.Functions[0].Stats[skipBoth] != [2]int{} || f.Functions[1].Stats[skipBoth] != [2]int{0, 3} {
		t.Fatalf("Скобка соседней функции попала в правки: %v", f.Functions)
	}
	f = compare(t, "a.cpp", next, first)
	if len(f.Functions) != 2 || f.Functions[0].Stats[skipBoth] != [2]int{} || f.Functions[1].Stats[skipBoth] != [2]int{3, 0} {
		t.Fatalf("Скобка соседней функции попала в удаления: %v", f.Functions)
	}
}

func TestFunctions(t *testing.T) {
	code := "int prev() { return 1; } // inline\n// separate\n\n// fn\n/* note */\nint\nA::next(int x) {\n    return x;\n}\n"
	f := compare(t, "a.cpp", code, strings.Replace(code, "return x", "return 2", 1))
	if len(f.Functions) != 2 || f.Functions[0].Stats != (counts{}) {
		t.Fatalf("Ожидалось две функции, первая без правок: %v", f.Functions)
	}
	fn := f.Functions[1]
	if fn.Name != "A::next" || fn.Context != 3 || fn.Start != 5 || fn.Header != 7 || fn.End != 9 || fn.Stats[1] != [2]int{1, 1} {
		t.Errorf("Неверные границы: %+v", fn)
	}
	f = compare(t, "a.cpp", code, "")
	if len(f.Functions) != 2 || f.Functions[1].Stats[1] != [2]int{6, 0} {
		t.Fatalf("Потеряна удалённая функция: %v", f.Functions)
	}
}

func repoForTest(t *testing.T) (*repository, func(...string) string, func(string, string)) {
	t.Helper()
	dir := t.TempDir()
	t.Setenv("GIT_CONFIG_GLOBAL", os.DevNull)
	t.Setenv("GIT_CONFIG_NOSYSTEM", "1")
	run := func(args ...string) string {
		t.Helper()
		out, err := git(dir, args...)
		if err != nil {
			t.Fatal(err)
		}
		return strings.TrimSpace(out)
	}
	run("init", "--quiet", "-b", "main")
	run("config", "user.name", "Review Test")
	run("config", "user.email", "review@example.org")
	run("config", "core.autocrlf", "false")
	repo, err := openRepository(dir, 8<<20)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { repo.root.Close() })
	return repo, run, func(path, data string) {
		t.Helper()
		if err := os.WriteFile(filepath.Join(dir, path), []byte(data), 0600); err != nil {
			t.Fatal(err)
		}
	}
}

func TestRepository(t *testing.T) {
	repo, run, write := repoForTest(t)
	state := func() snapshot {
		t.Helper()
		s, entries, err := repo.status()
		if err != nil {
			t.Fatal(err)
		}
		if err := repo.history(&s); err != nil {
			t.Fatal(err)
		}
		s.Files = repo.files(entries, nil, nil)
		return s
	}
	write("first.c", "int f() { return 1; }\n")
	write(".gitignore", "*.log\n")
	write("hidden.log", "ignored")
	write("empty.h", "")
	write("blob.bin", "bin\x00ary")
	if s := state(); s.Head != "" || len(s.Files) != 4 || s.Files[1].Note == "" || s.Files[2].Note == "" {
		t.Fatalf("Новый репозиторий: %+v", s)
	}
	run("add", ".")
	run("commit", "-qm", "root")
	s := state()
	if len(s.Commits) != 1 || len(s.Files) != 0 {
		t.Fatalf("Первый коммит: %+v", s)
	}
	first, err := repo.committed(s.Commits[0])
	if err != nil || len(first) != 4 || first[3].Stats[1] != [2]int{0, 1} {
		t.Fatalf("Корневой diff: %v, %v", err, first)
	}
	for _, f := range first {
		if f.Change != "added" {
			t.Errorf("Нет отметки добавления %s", f.Path)
		}
	}
	run("remote", "add", "origin", ".")
	run("update-ref", "refs/remotes/origin/main", "HEAD")
	run("branch", "--set-upstream-to", "origin/main")
	run("mv", "first.c", "renamed file.c")
	s = state()
	if len(s.Commits) != 0 || len(s.Files) != 1 || s.Files[0].Previous != "first.c" || s.Files[0].Change != "" {
		t.Fatalf("Переименование: %+v", s)
	}
	run("commit", "-qm", "rename", "-m", "Описание коммита")
	write("renamed file.c", "int f() { return 2; }\n")
	run("add", "renamed file.c")
	write("renamed file.c", "int f() { return 3; }\nint g() { return 4; }\n")
	run("rm", "-q", "blob.bin")
	write("новый файл.txt", "new\n")
	s = state()
	if len(s.Commits) != 1 || s.Commits[0].Body != "Описание коммита" || s.Upstream != "origin/main" || len(s.Files) != 3 {
		t.Fatalf("Неверная сводка: %+v", s)
	}
	files, err := repo.committed(s.Commits[0])
	if err != nil || len(files) != 1 || files[0].Previous != "first.c" || files[0].Path != "renamed file.c" {
		t.Fatalf("Ошибка коммита: %v, %v", err, files)
	}
	if f := s.Files[1]; f.Path != "renamed file.c" || f.Status != "MM" || f.Stats[1] != [2]int{1, 2} || !strings.Contains(string(f.body), "return 3") {
		t.Errorf("Сравнение с HEAD: %+v", f)
	}
	if s.Files[0].Change != "deleted" || s.Files[1].Change != "" || s.Files[2].Change != "added" {
		t.Error("Неверные значки локальных файлов")
	}
	_, entries, err := repo.status()
	if err != nil || !slices.Equal(s.Files, repo.files(entries, s.Files, nil)) {
		t.Errorf("Кэш неизменённых файлов: %v", err)
	}
}

func TestWatcher(t *testing.T) {
	repo, run, write := repoForTest(t)
	write(".gitignore", "*.log\n")
	run("add", ".")
	run("commit", "-qm", "init")
	if err := os.Mkdir(filepath.Join(repo.dir, "src"), 0700); err != nil {
		t.Fatal(err)
	}
	write("src/debug.log", "ignored")
	a := &app{repo: repo, changed: make(chan struct{}), rescan: make(chan struct{}, 1)}
	ctx, stop := context.WithCancel(t.Context())
	done := make(chan struct{})
	go func() { defer close(done); a.watch(ctx) }()
	defer func() { stop(); <-done }()
	await := func(check func(snapshot) bool) {
		t.Helper()
		until := time.After(4 * time.Second)
		for {
			a.mu.RLock()
			s, c := a.state, a.changed
			a.mu.RUnlock()
			if check(s) {
				return
			}
			select {
			case <-c:
			case <-until:
				t.Fatalf("Уведомление не получено: %+v", s)
			}
		}
	}
	await(func(s snapshot) bool { return s.Monitor == "watch" })
	write("src/a.c", "int x;\n")
	await(func(s snapshot) bool { return len(s.Files) == 1 && s.Files[0].Path == "src/a.c" })
	write("src/a.c", "int x;\nint y;\n")
	await(func(s snapshot) bool { return len(s.Files) == 1 && s.Files[0].Stats[1] == [2]int{0, 2} })
	if err := os.Rename(filepath.Join(repo.dir, "src/a.c"), filepath.Join(repo.dir, "src/b.c")); err != nil {
		t.Fatal(err)
	}
	await(func(s snapshot) bool { return len(s.Files) == 1 && s.Files[0].Path == "src/b.c" })
	run("add", ".")
	run("commit", "-qm", "new")
	await(func(s snapshot) bool { return len(s.Files) == 0 && len(s.Commits) == 2 })
	run("update-ref", "refs/remotes/origin/main", "HEAD")
	await(func(s snapshot) bool { return len(s.Commits) == 0 })
	if err := os.Mkdir(filepath.Join(repo.dir, "generated"), 0700); err != nil {
		t.Fatal(err)
	}
	write("generated/first.c", "int first;\n")
	await(func(s snapshot) bool { return len(s.Files) == 1 && s.Files[0].Path == "generated/first.c" })
	write("generated/first.c", "int first;\nint second;\n")
	await(func(s snapshot) bool { return len(s.Files) == 1 && s.Files[0].Stats[1] == [2]int{0, 2} })
}
