package main

import (
	"bytes"
	"fmt"
	"log"
	"path/filepath"
	"regexp"
	"slices"
	"sort"
	"strings"
	"unicode/utf16"
	"unicode/utf8"

	"github.com/aymanbagabas/go-udiff/lcs"
	ts "github.com/tree-sitter/go-tree-sitter"
	c "github.com/tree-sitter/tree-sitter-c/bindings/go"
	cpp "github.com/tree-sitter/tree-sitter-cpp/bindings/go"
)

// Индекс — комбинация двух независимых фильтров. Слева число удалённых
// строк, справа число добавленных. При переключении не перечитываем Git.
const (
	skipFormat   = 1
	skipComments = 2
	skipBoth     = skipFormat | skipComments
)

type counts [4][2]int

type function struct {
	Name      string `json:"name"`
	Change    string `json:"change,omitempty"`
	scope     string
	signature string
	Context   int    `json:"context"` // Начало комментария в выровненном сравнении.
	Start     int    `json:"start"`
	Header    int    `json:"header"` // Первая строка после открывающей скобки.
	End       int    `json:"end"`
	First     int    `json:"first"` // Реальные номера в новой версии, для удалённых функций — в старой.
	Last      int    `json:"last"`
	Stats     counts `json:"stats"`
}

type file struct {
	ID         string      `json:"id"`
	Path       string      `json:"path"`
	Previous   string      `json:"previous,omitempty"`
	Status     string      `json:"status"`
	Change     string      `json:"change,omitempty"`
	Lang       string      `json:"lang"`
	Note       string      `json:"note,omitempty"`
	Stats      counts      `json:"stats"`
	Formatting int         `json:"formatting"`
	Comments   int         `json:"comments"`
	Functions  []*function `json:"functions"`
	EOL        [2]string   `json:"eol"`
	spec       entry
	body       []byte
}

// Номера исходных строк начинаются с 1. Ноль означает пропуск.
// Каждому набору фильтров соответствуют два бита правок слева и справа.
type row [3]int
type document struct {
	Lines [2][]string `json:"lines"`
	Rows  []row       `json:"rows"`
	// Конец кода перед комментарием в координатах Monaco. Отрицательное
	// значение исключает посимвольную подсветку для комментария внутри выражения.
	CodeEnd [2]map[int]int `json:"codeEnd"`
}

type interval struct {
	start, end int
	comment    bool
}
type source struct {
	lines     []string
	protected map[int][]interval
	comments  map[int]bool
	funcs     []function
}

func language(path string) string {
	switch strings.ToLower(filepath.Ext(path)) {
	case ".c":
		return "c"
	case ".cc", ".cpp", ".cxx", ".c++", ".h", ".hpp", ".hxx", ".hh", ".inl", ".ipp", ".tpp", ".ixx":
		return "cpp"
	case ".md", ".markdown", ".mdown", ".mkd":
		return "markdown"
	default:
		return "plaintext"
	}
}

func (s *source) protect(n *ts.Node, origin ts.Point) {
	comment := n.Kind() == "comment"
	first, last := n.StartPosition(), n.EndPosition()
	if first.Row == 0 {
		first.Column += origin.Column
	}
	if last.Row == 0 {
		last.Column += origin.Column
	}
	first.Row += origin.Row
	last.Row += origin.Row
	for i := int(first.Row); i <= int(last.Row) && i < len(s.lines); i++ {
		if comment {
			s.comments[i] = true
		}
		a, b := 0, len(s.lines[i])
		if i == int(first.Row) {
			a = int(first.Column)
		}
		if i == int(last.Row) {
			b = int(last.Column)
		}
		if b > a && b <= len(s.lines[i]) {
			s.protected[i] = append(s.protected[i], interval{a, b, comment})
		}
	}
}

// Tree-sitter выдаёт тело макроса одним узлом preproc_arg. Разбираем
// только фрагменты с возможным комментарием, чтобы отличить его от строки.
func (s *source) macroComments(n *ts.Node, data []byte, parser *ts.Parser, query *ts.Query) error {
	body := data[n.StartByte():n.EndByte()]
	if !bytes.Contains(body, []byte("//")) && !bytes.Contains(body, []byte("/*")) {
		return nil
	}
	tree := parser.Parse(body, nil)
	if tree == nil {
		return fmt.Errorf("не удалось разобрать макрос в строке %d", n.StartPosition().Row+1)
	}
	defer tree.Close()
	cursor := ts.NewQueryCursor()
	defer cursor.Close()
	matches := cursor.Matches(query, tree.RootNode(), body)
	for m := matches.Next(); m != nil; m = matches.Next() {
		if node := &m.Captures[0].Node; node.Kind() == "comment" {
			s.protect(node, n.StartPosition())
		}
	}
	return nil
}

// Извлекаем функции из синтаксического дерева. Диапазоны строковых литералов
// и комментариев нужны для сравнения без потери значащих пробелов и скобок.
func (s *source) parse(data []byte, lang string) error {
	if len(data) == 0 || (lang != "c" && lang != "cpp") {
		return nil
	}
	grammar := ts.NewLanguage(c.Language())
	pattern := "(function_definition) @fn (preproc_arg) @arg (comment) @keep (string_literal) @keep (char_literal) @keep"
	if lang == "cpp" {
		grammar = ts.NewLanguage(cpp.Language())
		pattern += " (raw_string_literal) @keep"
	}
	parser := ts.NewParser()
	defer parser.Close()
	if err := parser.SetLanguage(grammar); err != nil {
		return err
	}
	tree := parser.Parse(data, nil)
	if tree == nil {
		return fmt.Errorf("Tree-sitter не построил дерево %s", lang)
	}
	defer tree.Close()
	query, err := ts.NewQuery(grammar, pattern)
	if err != nil {
		return err
	}
	defer query.Close()
	cursor := ts.NewQueryCursor()
	defer cursor.Close()
	matches := cursor.Matches(query, tree.RootNode(), data)
	s.protected = make(map[int][]interval)
	s.comments = make(map[int]bool)
	for m := matches.Next(); m != nil; m = matches.Next() {
		n := &m.Captures[0].Node
		if n.Kind() == "preproc_arg" {
			if err := s.macroComments(n, data, parser, query); err != nil {
				return err
			}
			continue
		}
		if n.Kind() != "function_definition" {
			s.protect(n, ts.Point{})
			continue
		}
		decl, body := n.ChildByFieldName("declarator"), n.ChildByFieldName("body")
		if decl == nil || body == nil {
			continue
		}
		signature := strings.Join(strings.Fields(decl.Utf8Text(data)), "")
		for {
			child := decl.ChildByFieldName("declarator")
			if child == nil {
				break
			}
			decl = child
		}
		name := decl.Utf8Text(data)
		if name == "" || len(name) > 512 {
			continue
		}
		for p := n.Parent(); p != nil && p.Kind() == "template_declaration"; p = n.Parent() {
			n = p
		}
		start := int(n.StartPosition().Row)
		var scope string
		for parent := n.Parent(); parent != nil; parent = parent.Parent() {
			switch parent.Kind() {
			case "namespace_definition", "class_specifier", "struct_specifier", "union_specifier":
				if id := parent.ChildByFieldName("name"); id != nil {
					scope = id.Utf8Text(data) + "::" + scope
				}
			}
		}
		context := start
		for p := n.PrevNamedSibling(); p != nil && p.Kind() == "comment"; p = p.PrevNamedSibling() {
			pos := p.StartPosition()
			if int(p.EndPosition().Row)+1 != context || strings.TrimSpace(s.lines[pos.Row][:pos.Column]) != "" {
				break
			}
			context = int(pos.Row)
		}
		end := min(len(s.lines), int(body.EndPosition().Row)+1)
		if start >= end {
			continue
		}
		s.funcs = append(s.funcs, function{Name: name, scope: scope, signature: signature, Context: context, Start: start, Header: min(end, int(body.StartPosition().Row)+1),
			End: end, First: start + 1, Last: end})
	}
	return nil
}

// Сначала распознаём длинные операторы. Удалять все пробелы нельзя:
// «a + +b» и «a++b», как и «unsigned int» и «unsignedint», различны.
var tokenRE = regexp.MustCompile(`(?:0[xX][0-9a-fA-F.]+[pP]|[0-9.]+[eE])[+-]?[0-9]+[a-zA-Z]*|(?:[0-9]|\.[0-9])[\w.']*|[\pL\pN_$]+|>>=|<<=|<=>|->\*|\.\.\.|\+\+|--|->|::|\.\*|&&|\|\||<<|>>|##|//|/\*|[+\-*/%&|^!=<>]=|<:|:>|<%|%>|%:|[^\s]`)

type parts struct {
	keys []string
	line []int
}

// Пропускаем только комментарии, распознанные парсером. Между двумя
// токенами оставляем разделитель, чтобы "int/**/x" не превратилось в "intx".
func (s *source) codeLine(i int) (string, bool) {
	raw := s.lines[i]
	if !s.comments[i] {
		return raw, true
	}
	var code strings.Builder
	start := 0
	for _, span := range s.protected[i] {
		if !span.comment || span.start < start {
			continue
		}
		code.WriteString(raw[start:span.start])
		start = span.end
		if code.Len() == 0 || start == len(raw) {
			continue
		}
		prefix := code.String()
		if strings.HasSuffix(prefix, " ") || strings.HasSuffix(prefix, "\t") {
			for start < len(raw) && (raw[start] == ' ' || raw[start] == '\t') {
				start++
			}
		} else if raw[start] != ' ' && raw[start] != '\t' {
			code.WriteByte(' ')
		}
	}
	code.WriteString(raw[start:])
	line := strings.TrimRight(code.String(), " \t")
	return line, line != ""
}

func (s *source) inlineEnd(i int) int {
	line := s.lines[i]
	for _, span := range s.protected[i] {
		if !span.comment {
			continue
		}
		if strings.TrimSpace(line[span.end:]) != "" {
			return -1
		}
		n := 0
		for _, r := range strings.TrimRight(line[:span.start], " \t") {
			n += utf16.RuneLen(r)
		}
		return n
	}
	return -1
}

func (s *source) pieces(start, end, mode int) parts {
	var p parts
	for i := start; i < end; i++ {
		raw := s.lines[i]
		emit := func(key string) { p.keys = append(p.keys, key); p.line = append(p.line, i-start) }
		if mode == skipComments {
			if line, keep := s.codeLine(i); keep {
				emit(line)
			}
			continue
		}
		// В директивах и их продолжениях пробел перед скобкой макроса может быть значимым.
		if strings.HasPrefix(strings.TrimSpace(raw), "#") || strings.HasSuffix(raw, "\\") || i > 0 && strings.HasSuffix(s.lines[i-1], "\\") {
			if mode == skipBoth {
				if line, keep := s.codeLine(i); keep {
					emit("#" + line)
				}
			} else {
				emit("#" + raw)
			}
			continue
		}
		var key strings.Builder
		flush := func() {
			if key.Len() != 0 {
				emit(key.String())
				key.Reset()
			}
		}
		code := func(text string) {
			for _, token := range tokenRE.FindAllString(text, -1) {
				if token == "{" || token == "}" {
					flush()
					emit(token)
					continue
				}
				key.WriteString(token)
				key.WriteByte(0)
			}
		}
		before := len(p.keys)
		offset := 0
		for _, span := range s.protected[i] {
			if span.start < offset {
				continue
			}
			code(raw[offset:span.start])
			if !span.comment || mode != skipBoth {
				key.WriteString(raw[span.start:span.end])
				key.WriteByte(0)
			}
			offset = span.end
		}
		code(raw[offset:])
		flush()
		if len(p.keys) == before && !(mode == skipBoth && s.comments[i]) {
			emit("")
		}
	}
	return p
}

// Поиск LCS ограничен сотней правок. В большой замене ищем общую строку
// около середины и повторяем сравнение с обеих сторон от неё. Выбираем
// ближайшее к центру вхождение, даже если строка в файле повторяется.
func diffLines(a, b []string) []lcs.Diff {
	var result []lcs.Diff
	var compare func(int, int, int, int)
	compare = func(left, end, right, stop int) {
		for _, e := range lcs.DiffLines(a[left:end], b[right:stop]) {
			e.Start += left
			e.End += left
			e.ReplStart += right
			e.ReplEnd += right
			n, m := e.End-e.Start, e.ReplEnd-e.ReplStart
			if n+m >= 100 && n > 0 && m > 0 {
				x, y := e.Start+n/2, e.ReplStart+m/2
				nearest := make(map[string]int, m)
				for j := e.ReplStart; j < e.ReplEnd; j++ {
					if prev, ok := nearest[b[j]]; !ok || j-y < y-prev {
						nearest[b[j]] = j
					}
				}
				best, i, j := n+m, -1, -1
				for k := e.Start; k < e.End; k++ {
					if l, ok := nearest[a[k]]; ok {
						distance := max(x-k, k-x) + max(y-l, l-y)
						if distance < best {
							best, i, j = distance, k, l
						}
					}
				}
				if i >= 0 {
					compare(e.Start, i, e.ReplStart, j)
					compare(i+1, e.End, j+1, e.ReplEnd)
					continue
				}
			}
			result = append(result, e)
		}
	}
	compare(0, len(a), 0, len(b))
	return result
}

// На каждый режим отведён один бит из каждой пары. Перед записью
// в строку сравнения сдвигаем маску правой стороны на один разряд.
const allModes = 0x55

func (d *document) block(a, b *source, edit lcs.Diff, filter bool) {
	na, nb := edit.End-edit.Start, edit.ReplEnd-edit.ReplStart
	src := [2]*source{a, b}
	base := [2]int{edit.Start, edit.ReplStart}
	flags := [2][]int{make([]int, na), make([]int, nb)}
	comments := false
	for side, values := range flags {
		for j := range values {
			i := base[side] + j
			values[j] = 1 // В исходном diff изменена каждая строка блока.
			if !filter || na == 0 || nb == 0 {
				values[j] = allModes
				if filter && src[side].comments[i] {
					if _, keep := src[side].codeLine(i); !keep {
						values[j] = 0x05
					}
				}
			} else if src[side].comments[i] {
				comments = true
			}
		}
	}

	var x, y parts
	var changes []lcs.Diff
	if filter && na != 0 && nb != 0 {
		// Без комментариев достаточно одного сравнения с нормализацией.
		for mode := skipFormat; mode <= skipBoth; mode++ {
			if mode == skipComments && !comments {
				for _, values := range flags {
					for i, value := range values {
						values[i] |= value << 4
					}
				}
				break
			}
			x, y = a.pieces(edit.Start, edit.End, mode), b.pieces(edit.ReplStart, edit.ReplEnd, mode)
			changes = diffLines(x.keys, y.keys)
			bit := 1 << (2 * mode)
			for _, e := range changes {
				for _, line := range x.line[e.Start:e.End] {
					flags[0][line] |= bit
				}
				for _, line := range y.line[e.ReplStart:e.ReplEnd] {
					flags[1][line] |= bit
				}
			}
		}
	}
	// Привязываем совпавший код к исходным строкам, сохраняя физическую нумерацию.
	left, right := 0, 0
	appendTo := func(l, r int) {
		for left < l || right < r {
			var row row
			if left < l {
				row[0] = edit.Start + left + 1
				row[2] = flags[0][left]
				left++
			}
			if right < r {
				row[1] = edit.ReplStart + right + 1
				row[2] |= flags[1][right] << 1
				right++
			}
			d.Rows = append(d.Rows, row)
		}
	}
	i, j := 0, 0
	for _, e := range append(changes, lcs.Diff{Start: len(x.line), ReplStart: len(y.line)}) {
		for i < e.Start && j < e.ReplStart {
			l, r := x.line[i], y.line[j]
			if l >= left && r >= right {
				appendTo(l, r)
				appendTo(l+1, r+1)
			}
			i++
			j++
		}
		i, j = e.End, e.ReplEnd
	}
	appendTo(na, nb)
}

func (d *document) align(src [2]*source, filter bool) {
	a, b := src[0], src[1]
	left, right := 0, 0
	equal := func(end int) {
		for left < end {
			// Текст строки может сохраниться, но оказаться внутри нового
			// многострочного комментария. Показываем исчезновение самого кода.
			mask := 0
			if filter && a.comments[left] != b.comments[right] && strings.TrimSpace(a.lines[left]) != "" {
				_, before := a.codeLine(left)
				_, after := b.codeLine(right)
				if before != after {
					mask = (1 << (2 * skipComments)) | (1 << (2 * skipBoth))
					if after {
						mask <<= 1
					}
				}
			}
			left++
			right++
			d.Rows = append(d.Rows, row{left, right, mask})
		}
	}
	section := func(end, stop int) {
		x, y := a.lines[left:end], b.lines[right:stop]
		if !slices.Equal(x, y) {
			l, r := left, right
			for _, edit := range diffLines(x, y) {
				edit.Start += l
				edit.End += l
				edit.ReplStart += r
				edit.ReplEnd += r
				equal(edit.Start)
				d.block(a, b, edit, filter)
				left, right = edit.End, edit.ReplEnd
			}
		}
		equal(end)
	}
	// Не даём LCS совместить последнюю скобку старой функции со скобкой
	// соседней новой. У перегрузок и методов сверяем область и сигнатуру.
	bySignature := make(map[string]int, len(a.funcs))
	for i, fn := range a.funcs {
		bySignature[fn.scope+fn.signature] = i
	}
	for _, fn := range b.funcs {
		if i, ok := bySignature[fn.scope+fn.signature]; ok {
			prev := a.funcs[i]
			if prev.Context < left || fn.Context < right {
				continue
			}
			section(prev.Context, fn.Context)
			section(prev.End, fn.End)
		}
	}
	section(len(a.lines), len(b.lines))
}

func (c *counts) add(mask int) {
	for mode := range c {
		c[mode][0] += mask & 1
		c[mode][1] += (mask >> 1) & 1
		mask >>= 2
	}
}

func (f *file) analyze(data [2][]byte) (*document, error) {
	f.Lang = language(f.Path)
	d := &document{Rows: []row{}}
	src := [2]*source{{}, {}}
	filter := f.Lang == "c" || f.Lang == "cpp"
	var eof [2]bool
	for side, raw := range data {
		if bytes.IndexByte(raw, 0) >= 0 || !utf8.Valid(raw) {
			f.Note = "Двоичный файл или текст не в UTF-8"
			return nil, nil
		}
		f.EOL[side] = "LF"
		if bytes.Contains(raw, []byte("\r\n")) {
			raw = bytes.ReplaceAll(raw, []byte("\r\n"), []byte("\n"))
			f.EOL[side] = "CRLF"
		}
		eof[side] = len(raw) > 0 && raw[len(raw)-1] != '\n'
		s := src[side]
		s.lines = []string{}
		if len(raw) > 0 {
			s.lines = strings.Split(strings.TrimSuffix(string(raw), "\n"), "\n")
		}
		d.Lines[side] = s.lines
		if err := s.parse(raw, f.Lang); err != nil {
			log.Printf("Tree-sitter: %s, сторона %d: %v, показываем все правки", f.Path, side, err)
			filter = false
		}
	}
	d.align(src, filter)
	if eof[0] != eof[1] && len(d.Rows) > 0 {
		last := &d.Rows[len(d.Rows)-1]
		for side := 0; side < 2; side++ {
			if last[side] != 0 {
				flags := allModes
				if filter {
					if _, keep := src[side].codeLine(last[side] - 1); !keep {
						flags = 0x05
					}
				}
				last[2] |= flags << side
			}
		}
	}
	var aligned [2][]int
	for side := range src {
		aligned[side] = make([]int, len(src[side].lines)+1)
	}
	style, comment := false, false
	for i, r := range d.Rows {
		f.Stats.add(r[2])
		formatted := (r[2]&3)&^(r[2]>>2) != 0
		commented := (r[2]&3)&^(r[2]>>4) != 0
		if formatted && !style {
			f.Formatting++
		}
		if commented && !comment {
			f.Comments++
		}
		style, comment = formatted, commented
		for side := 0; side < 2; side++ {
			if r[side] > 0 {
				aligned[side][r[side]] = i
				if r[2]&3 == 3 && src[side].comments[r[side]-1] {
					if d.CodeEnd[side] == nil {
						d.CodeEnd[side] = map[int]int{}
					}
					d.CodeEnd[side][r[side]] = src[side].inlineEnd(r[side] - 1)
				}
			}
		}
	}
	f.Functions = compareFunctions(src, aligned, d.Rows)
	return d, nil
}

// Функцию определяем по имени и области видимости. Среди перегрузок сначала
// сопоставляем одинаковые сигнатуры, затем изменения параметров на месте.
// Отдельные счётчики сторон исключают соседнюю функцию при замене одной другой.
func compareFunctions(src [2]*source, aligned [2][]int, rows []row) []*function {
	old := make(map[string][]*function)
	result := make([]*function, 0, len(src[1].funcs))
	for side, s := range src {
		line := aligned[side]
		for j := range s.funcs {
			fn := &s.funcs[j]
			fn.Context = line[fn.Context+1]
			fn.Start = line[fn.Start+1]
			fn.Header = line[fn.Header] + 1
			fn.End = line[fn.End] + 1
			for _, r := range rows[fn.Context:fn.End] {
				fn.Stats.add(r[2] & (allModes << side))
			}
			if side == 0 {
				fn.Change = "deleted"
				key := fn.scope + fn.Name
				old[key] = append(old[key], fn)
			} else {
				fn.Change = "added"
				result = append(result, fn)
			}
		}
	}
	for _, exact := range []bool{true, false} {
		for _, fn := range result {
			if fn.Change == "" {
				continue
			}
			var other *function
			best := len(rows) + 1
			for _, candidate := range old[fn.scope+fn.Name] {
				if candidate.Change == "" {
					continue
				}
				if exact && candidate.signature != fn.signature {
					continue
				}
				if !exact && (candidate.End <= fn.Start || fn.End <= candidate.Start) {
					continue
				}
				if distance := max(fn.Start-candidate.Start, candidate.Start-fn.Start); distance < best {
					best, other = distance, candidate
				}
			}
			if other == nil {
				continue
			}
			fn.Change, other.Change = "", ""
			if other.End > fn.Start && fn.End > other.Start {
				fn.Context = min(fn.Context, other.Context)
				fn.Start = min(fn.Start, other.Start)
				fn.Header = max(fn.Header, other.Header)
				fn.End = max(fn.End, other.End)
			}
			for mode := range fn.Stats {
				fn.Stats[mode][0] = other.Stats[mode][0]
			}
		}
	}
	for i := range src[0].funcs {
		if fn := &src[0].funcs[i]; fn.Change != "" {
			result = append(result, fn)
		}
	}
	sort.SliceStable(result, func(i, j int) bool { return result[i].Start < result[j].Start })
	return result
}
