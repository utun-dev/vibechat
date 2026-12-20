"use strict";

const $ = selector => document.querySelector(selector);
const icon = name => `<svg class="ico"><use href="#${name}"/></svg>`;
const ignore = $("#ignore");
const ignoreComments = $("#ignoreComments");
const search = $("#filter");
const rail = $("#rail");
const preview = $("#mdPreview");
let markdown = null, readMarkdown = true, previewTop = 0, standalone = false;
const tip = $("#tip");
const mobile = matchMedia("(max-width:740px)");
const css = name => getComputedStyle(document.documentElement).getPropertyValue("--" + name).trim();
const rowHeight = () => parseInt(css("row"));
let selected = 0, current, hunks = [], active = 0, scopes = [], syncing = false;
let compact = false, positions = [], shown = [], folds = [], focused = null;
let pinned = null;
const unfolded = new Set();
const contextLines = 20;

function fileIcon(ext) {
    if (ext === "markdown") {
        return '<svg class="type" viewBox="0 0 22 18" aria-hidden="true"><rect x="0" y="1" width="22" height="16" rx="3" fill="var(--c)"/>' +
            '<path d="M4 13V5l4 5 4-5v8M17 5v8m-3-3 3 3 3-3" stroke="white" fill="none" stroke-width="1.7" stroke-linejoin="round"/></svg>';
    }
    if (ext === "txt") {
        return '<svg class="ico" style="color:var(--text)" viewBox="0 0 24 24"><path d="M5 2h10l4 4v16H5ZM9 11h6m-6 4h6M14 2v5h5"/></svg>';
    }
    const header = ext === "h";
    const cpp = ext === "cpp";
    const tint = header ? "header" : ext;
    const glyph = header ? "M6 4v10m6-10v10M6 9h6" : "M11 5a4.7 4.7 0 1 0 0 8";
    return `<svg class="type" viewBox="0 0 18 18" aria-hidden="true">
        <path d="M9 0 17 4.5v9L9 18l-8-4.5v-9Z" fill="var(--${tint})"/>
        <path d="${glyph}" transform="translate(${cpp ? -2 : 0} 0)" stroke="white" fill="none" stroke-width="1.8"/>
        ${cpp ? '<path stroke="white" d="M10 9h3m-1.5-1.5v3M14 9h3m-1.5-1.5v3"/>' : ""}
    </svg>`;
}

let revisions = [{hash: "", files: []}];
let head = "", pending = 0, refreshID = 0;
const escapeText = text => String(text).replace(/[&<>"']/g, ch =>
    ({"&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;"})[ch]);
// Каждой комбинации переключателей соответствуют два бита и пара счётчиков.
const modeIndex = () => Number(ignore.checked) + 2 * Number(ignoreComments.checked);
const changed = (row, side) => row.mask & (1 << (modeIndex() * 2 + side));
const anyChange = row => row.mask & (3 << (modeIndex() * 2));
const count = (file, fn) => (fn || file).stats[modeIndex()];

function changeIcon(item, method = false) {
    if (!item.change) {
        if (method || ["M", "MM"].includes(item.status)) return "";
        return `<span class="badge">${escapeText(item.status)}</span>`;
    }
    const added = item.change === "added";
    const title = method ? (added ? "Новая функция" : "Функция удалена") : (added ? "Новый файл" : "Файл удалён");
    return `<span class="change-kind ${added ? "added" : "deleted"}" title="${title}" role="img" aria-label="${title}">
        <svg viewBox="0 0 16 16" aria-hidden="true"><path d="M4 8h8${added ? "M8 4v8" : ""}"/></svg></span>`;
}

function stats([minus, plus]) {
    return `<span class="plus">+${plus}</span><span class="minus">−${minus}</span>`;
}

function pathLabel(path, full) {
    const cut = path.lastIndexOf("/") + 1;
    const dir = escapeText(path.slice(0, cut)).replaceAll("/", full ? " / " : "/<wbr>");
    return `<span class="dir">${dir}</span>${escapeText(path.slice(cut))}`;
}

function listFiles() {
    const files = revisions[selected].files || [];
    const totals = [0, 0];
    const visible = [];
    const query = search.value.trim().toLowerCase();
    files.forEach((file, i) => {
        const numbers = count(file);
        numbers.forEach((n, side) => totals[side] += n);
        const pathMatches = file.path.toLowerCase().includes(query);
        const expanded = file.expanded || !pathMatches;
        const methods = [];
        let hasMethods = false;
        for (const fn of file.functions) {
            if (!pathMatches && !`${fn.name}()`.toLowerCase().includes(query)) continue;
            const delta = count(file, fn);
            if (!delta.some(Boolean)) continue;
            hasMethods = true;
            if (!expanded) break;
            methods.push(`<button class="method" data-fn="${fn.index}" aria-current="${focused === fn}"
                title="${escapeText(fn.name)}() · ${fn.first}–${fn.last}">
                <span class="symbol" aria-hidden="true">ƒ</span><span class="name">${escapeText(fn.name)}()</span>
                ${changeIcon(fn, true)}<span class="stats flex">${stats(delta)}</span></button>`);
        }
        if (!pathMatches && !hasMethods) return;
        const chosen = file === current;
        const toggle = hasMethods ? `<button class="expand" aria-controls="children-${i}" aria-expanded="${expanded}"
            title="Изменённые функции в ${escapeText(file.path)}">${icon("chevron")}</button>` : "";
        visible.push(`<div data-index="${i}" class="entry">
            <div class="file-row ${chosen ? "chosen" : ""}">${toggle}
                <button class="file" aria-pressed="${chosen}" title="${escapeText(file.previous ? file.previous + ' → ' + file.path : file.path)}">
                    ${fileIcon(file.ext)}<span class="path">${pathLabel(file.path, false)}</span>
                    ${changeIcon(file)}
                    <span class="stats flex">(${stats(numbers)})</span></button>
            </div>
            <div class="children" id="children-${i}" ${expanded && methods.length ? "" : "hidden"}>${methods.join("")}</div>
        </div>`);
    });
    $("#files").innerHTML = visible.join("") || `<div class="empty">${query ? "Совпадений нет" : "Нет изменённых файлов"}</div>`;
    $("#total").textContent = search.value ? visible.length + " / " + files.length : files.length;
    $("#totals").innerHTML = stats(totals);
    $("#totals").title = "Всего в выбранном наборе файлов";
}

function setTheme(dark) {
    document.documentElement.classList.toggle("dark", dark);
    $("#theme").title = dark ? "Светлая тема" : "Тёмная тема";
    $("#theme").innerHTML = icon(dark ? "sun" : "moon");
    const colors = {
        "editor.background": css("paper"), "editor.foreground": css("ink"),
        "editorLineNumber.foreground": css("dim"), "editorLineNumber.activeForeground": css("muted"),
        "editor.selectionBackground": dark ? "#3878c866" : "#6a9ef859"
    };
    for (let n = 1; n <= 6; n++) {
        colors["editorBracketPairGuide.background" + n] = dark ? "#53677f" : "#b9c9dc";
        colors["editorBracketPairGuide.activeBackground" + n] = css("accent");
    }
    const token = (name, tint) => ({token: name, foreground: css(tint).slice(1)});
    const name = dark ? "review-dark" : "review-light";
    monaco.editor.defineTheme(name, {
        base: dark ? "vs-dark" : "vs", inherit: true, colors,
        rules: [
            token("identifier", "ink"), token("keyword", "keyword"), token("number", "constant"),
            token("string", "string"), token("delimiter", "ink"), {...token("comment", "comment"), fontStyle: "italic"},
            {...token("keyword.md", "type"), fontStyle: "bold"}, token("string.link.md", "accent-text"), token("variable.md", "fn"),
            {...token("strong.md", "ink"), fontStyle: "bold"}, {...token("emphasis.md", "ink"), fontStyle: "italic"},
            ...["int", "void", "unsigned", "bool", "struct", "double", "auto"].map(t => token("keyword." + t, "type"))
        ]
    });
    monaco.editor.setTheme(name);
}

const dimensions = () => ({
    fontSize: parseInt(css("size")), lineHeight: rowHeight(),
    lineNumbersMinChars: mobile.matches ? 3 : 5, lineDecorationsWidth: mobile.matches ? 15 : 35
});
const panes = ["#left", "#right"].map((id, side) => {
    const editor = monaco.editor.create($(id), {
        ...dimensions(), fontFamily: css("mono"), fontLigatures: false, model: null,
        readOnly: true, domReadOnly: true, ariaLabel: side ? "После изменения" : "До изменения",
        minimap: {enabled: false}, overviewRulerLanes: 0, overviewRulerBorder: false,
        stickyScroll: {enabled: false}, folding: false, renderLineHighlight: "none", renderWhitespace: "none",
        guides: {bracketPairs: true, bracketPairsHorizontal: false, indentation: false, highlightActiveBracketPair: true},
        bracketPairColorization: {enabled: false}, matchBrackets: "always",
        contextmenu: false, scrollBeyondLastLine: false, occurrencesHighlight: "off", selectionHighlight: false,
        scrollbar: {vertical: "hidden", verticalScrollbarSize: 0, horizontalScrollbarSize: 8, useShadows: false,
            ignoreHorizontalScrollbarInContentHeight: true},
        find: {addExtraSpaceOnTop: false}, scrollBeyondLastColumn: 1,
        smoothScrolling: false, wordWrap: "off", mouseWheelScrollSensitivity: 1
    });
    const hover = editor.createDecorationsCollection();
    editor.onMouseMove(({target}) => {
        if (!target.position || editor.hasTextFocus() || !editor.getSelection()?.isEmpty()) return;
        const model = editor.getModel();
        const line = target.position.lineNumber;
        const range = new monaco.Range(line, 1, line, model.getLineMaxColumn(line));
        const pair = model.bracketPairs.getBracketPairsInRange(range).findLast(p =>
            p.closingBracketRange && p.range.startLineNumber < p.range.endLineNumber && model.getValueInRange(p.openingBracketRange) === "{");
        if (!pair) return hover.clear();
        editor.setPosition(pair.openingBracketRange.getEndPosition());
        hover.set([pair.openingBracketRange, pair.closingBracketRange].map(range => ({range, options: {inlineClassName: "spot"}})));
    });
    editor.onMouseLeave(() => hover.clear());
    editor.onDidFocusEditorText(() => hover.clear());
    editor.onDidScrollChange(event => {
        if (syncing || markdown || !current?.rows || !event.scrollTopChanged) return;
        syncing = true;
        panes[1 - side].setScrollTop(event.scrollTop);
        syncing = false;
        updatePosition(true);
    });
    return editor;
});
const highlight = panes.map(editor => editor.createDecorationsCollection());

// WebKitGTK может надолго отложить фоновую раскраску после перехода
// в середину файла. Подготавливаем токены до конца видимой области.
let tokenFrame = 0;
function colorVisibleLines() {
    if (tokenFrame || current?.lang === "plaintext") return;
    tokenFrame = requestAnimationFrame(() => {
        tokenFrame = 0;
        for (const editor of panes) {
            const model = editor.getModel();
            const end = editor.getVisibleRanges().at(-1)?.endLineNumber;
            if (model && end) model.tokenization.forceTokenization(end);
        }
    });
}

function addFold(accessor, fold, afterLineNumber) {
    const domNode = document.createElement("div");
    const marginDomNode = document.createElement("div");
    domNode.className = "fold-line";
    marginDomNode.className = "fold-gutter";
    marginDomNode.textContent = "…";
    const button = document.createElement("button");
    button.innerHTML = icon("unfold") + `Показать скрытые строки (${fold.end - fold.start})`;
    // Иначе Monaco перехватывает указатель для выделения текста раньше отпускания кнопки.
    for (const element of [button, marginDomNode]) {
        element.onpointerdown = element.onmousedown = event => event.stopPropagation();
    }
    button.onclick = marginDomNode.onclick = () => {
        unfolded.add(fold.start);
        openFile(current, true);
    };
    domNode.append(button);
    accessor.addZone({afterLineNumber, heightInLines: 1, domNode, marginDomNode, showInHiddenAreas: true, suppressMouseDown: true});
}

function paint(editor, side) {
    const lines = [], decorations = [], gaps = [];
    for (const row of current.rows) {
        const text = row.text[side];
        const n = row.lines[side];
        if (!n) {
            if (!row.fold) {
                const prev = gaps.at(-1), striped = Boolean(anyChange(row));
                if (prev?.afterLineNumber === lines.length && prev.striped === striped) prev.height++;
                else gaps.push({afterLineNumber: lines.length, striped, height: 1});
            }
            continue;
        }
        const plain = text;
        lines.push(plain);
        const decorate = (col, len, options) => decorations.push({range: new monaco.Range(n, col, n, col + len), options});
        if (changed(row, side)) {
            decorate(1, 0, {isWholeLine: true, className: "change", marginClassName: "margin-change", lineNumberClassName: "changed"});
            const text = ignoreComments.checked && row.code ? row.code : row.text;
            const here = text[side], other = text[1 - side];
            if (here != null && other != null) {
                let left = 0, right = 0;
                const len = Math.min(here.length, other.length);
                while (left < len && here[left] === other[left]) left++;
                while (right < len - left && here.at(-1 - right) === other.at(-1 - right)) right++;
                if (left + right && here.length > left + right) decorate(left + 1, here.length - left - right, {inlineClassName: "word"});
            }
        }
        if (!current.isCode || lines.length > 20000 || /^\s*(\/\/|\/\*|\*)/.test(plain)) continue;
        for (const m of plain.matchAll(/\b([A-Z][A-Z_]+|[a-z_]\w*(?=\()|u?int\d+_t|\w+_t)\b/g)) {
            if (["if", "while", "for", "return"].includes(m[0])) continue;
            const kind = /^[A-Z]/.test(m[0]) ? "constant" : plain[m.index + m[0].length] === "(" ? "fn" : "type-name";
            decorate(m.index + 1, m[0].length, {inlineClassName: kind});
        }
    }
    // У пустой модели Monaco всегда есть одна физическая строка.
    editor.getContainerDomNode().classList.toggle("no-lines", lines.length === 0);
    if (!lines.length && gaps.length) gaps[0].height--;
    const old = editor.getModel();
    const model = monaco.editor.createModel(lines.join("\n"), current.lang);
    editor.setModel(model);
    old?.dispose();
    editor.createDecorationsCollection(decorations);
    const hidden = [];
    const zones = [];
    for (const fold of folds) {
        const numbers = current.rows.slice(fold.start, fold.end).map(row => row.lines[side]).filter(Boolean);
        const afterLineNumber = numbers.length ? numbers[0] - 1 : current.rows.slice(0, fold.start).filter(row => row.lines[side]).length;
        if (numbers.length) hidden.push(new monaco.Range(numbers[0], 1, numbers.at(-1), 1));
        zones.push({fold, afterLineNumber});
    }
    editor.setHiddenAreas(hidden);
    editor.changeViewZones(accessor => {
        for (const {fold, afterLineNumber} of zones) addFold(accessor, fold, afterLineNumber);
        for (const {afterLineNumber, striped, height} of gaps) {
            if (!height) continue;
            const domNode = document.createElement("div");
            if (striped) domNode.className = "gap";
            const marginDomNode = domNode.cloneNode();
            // Monaco оставляет разрывы в направляющих там, где в этой версии нет строки.
            const range = new monaco.Range(Math.max(1, afterLineNumber), 1, Math.min(model.getLineCount(), afterLineNumber + 1), 1);
            for (const pair of model.bracketPairs.getBracketPairsInRange(range).toArray()) {
                const end = pair.closingBracketRange;
                if (!end || end.startLineNumber <= afterLineNumber || pair.range.startLineNumber > afterLineNumber) continue;
                if (model.getValueInRange(pair.openingBracketRange) !== "{") continue;
                const guide = document.createElement("i");
                guide.className = "continuation";
                guide.style.left = (end.startColumn - 1) + "ch";
                domNode.append(guide);
            }
            accessor.addZone({afterLineNumber, heightInLines: height, domNode, marginDomNode});
        }
    });
}
// Каждое окно контекста ограничено своей функцией. Объединение окон одинаково для двух панелей.
function analyze() {
    hunks = [];
    const rows = current.rows;
    const keep = Array(rows.length).fill(!compact);
    rows.forEach((row, i) => {
        row.fold = null;
        if (!anyChange(row)) return;
        if (hunks.at(-1)?.end !== i || rows[i - 1]?.fn !== row.fn) hunks.push({start: i});
        hunks.at(-1).end = i + 1;
        if (!compact) return;
        let start = i, end = i + 1;
        while (start > 0 && i - start < contextLines && rows[start - 1].fn === row.fn) start--;
        while (end < rows.length && end - i <= contextLines && rows[end].fn === row.fn) end++;
        if (row.fn && start <= row.fn.start) start = row.fn.context;
        keep.fill(true, start, end);
    });
    if (!hunks.length) keep.fill(true);
    if (compact) markdown?.keepBlocks(keep);
    // У строки две координаты — в полном сравнении и на экране с учётом строк «…».
    positions = [];
    shown = [];
    folds = [];
    for (let i = 0; i < rows.length;) {
        if (keep[i]) {
            positions.push(shown.length);
            shown.push(i++);
            continue;
        }
        const start = i;
        while (i < rows.length && !keep[i]) i++;
        const fold = {start, end: i};
        const open = unfolded.has(start) || (i - start === 1 && rows[start].text.every(text => !text?.trim()));
        if (!open) folds.push(fold);
        for (let j = start; j < i; j++) {
            positions.push(shown.length);
            if (!open) rows[j].fold = fold;
            if (open || j === i - 1) shown.push(open ? j : start);
        }
    }
    positions.push(shown.length);
    scopes = current.functions.filter(fn => {
        let start = fn.start, end = fn.end;
        while (start < end && rows[start].fold) start++;
        while (end > start && rows[end - 1].fold) end--;
        fn.top = positions[start];
        fn.bottom = positions[end];
        return start < end;
    });
}

// Запас снизу позволяет поставить начало последней функции у верхнего края.
function padding() {
    const top = positions[scopes.at(-1)?.context ?? 0];
    return {bottom: Math.max(0, rail.clientHeight - (shown.length - top) * rowHeight())};
}
const mainPane = () => panes[Number(standalone)];
const height = () => markdown ? preview.scrollHeight : mainPane().getScrollHeight();
const scrollTop = () => markdown ? preview.scrollTop : mainPane().getScrollTop();
const rowTop = index => markdown ? markdown.offsets[index] : positions[index] * rowHeight();
const scrollLimit = () => height() - rail.clientHeight;
const clamp = (x, min, max) => Math.min(max, Math.max(min, x));

function setScroll(y) {
    if (markdown) {
        preview.scrollTop = clamp(y, 0, scrollLimit());
        previewTop = preview.scrollTop;
        return;
    }
    syncing = true;
    for (const editor of panes) editor.setScrollTop(clamp(y, 0, scrollLimit()));
    syncing = false;
}

// Для далёкого изменения оставляем над ним комментарий и все строки сигнатуры.
function pinHeader(fn, first) {
    const box = $(".pinned");
    if (!fn || first >= fn.bottom || first < positions[fn.header] || fn.header - fn.context + 2 >= rail.clientHeight / rowHeight()) {
        box.hidden = true;
        return;
    }
    box.hidden = false;
    if (pinned === fn) return;
    pinned = fn;
    const header = current.rows.slice(fn.context, fn.header);
    box.replaceChildren();
    panes.forEach((editor, side) => {
        const button = document.createElement("button");
        button.title = "Перейти к началу функции";
        const {contentLeft, lineNumbersWidth} = editor.getLayoutInfo();
        const content = header.map(row => {
            const n = row.lines[side];
            const prefix = `<span class="number" style="width:${lineNumbersWidth}px;margin-right:${contentLeft - lineNumbersWidth}px">${n || ""}</span>`;
            const text = n ? monaco.editor.colorizeModelLine(editor.getModel(), n, 4) : "";
            return `<span class="signature">${prefix}${text}</span>`;
        });
        button.innerHTML = content.join("");
        button.onclick = () => {
            const fold = current.rows[fn.context].fold;
            if (fold) {
                unfolded.add(fold.start);
                openFile(current, true);
            }
            setScroll(positions[fn.context] * rowHeight());
            updatePosition();
        };
        box.append(button);
    });
}

function updatePosition(follow = false, chosen = null) {
    if (!current?.rows?.length) return;
    if (!markdown) colorVisibleLines();
    const top = scrollTop();
    const first = top / rowHeight(), last = first + rail.clientHeight / rowHeight();
    const visible = scope => scope.top < last && scope.bottom > first;
    const percent = 100 * top / height();
    $("#thumb").hidden = !scrollLimit();
    $("#thumb").style.top = percent + "%";
    $("#thumb").style.height = 100 * rail.clientHeight / height() + "%";
    rail.setAttribute("aria-valuenow", Math.round(100 * top / (scrollLimit() || 1)));
    scopes.forEach(s => s.button.classList.toggle("visible", visible(s)));
    if (follow && hunks.length) {
        const distance = hunk => Math.abs(rowTop(hunk.start) - top - 6 * rowHeight());
        active = hunks.reduce((best, h, i) => distance(h) < distance(hunks[best]) ? i : best, 0);
    }
    const hunk = hunks[active];
    const fn = chosen || (hunk?.highlighted ? focused : hunk ? current.rows[hunk.start].fn : null);
    pinHeader(fn, first);
    if (hunk?.highlighted && fn === focused) return;
    $("#position").textContent = hunks.length ? `${active + 1} из ${hunks.length}` : "Нет изменений";
    $("#prev").disabled = $("#next").disabled = hunks.length < 2;
    $("#position").title = "Блоки изменений в файле";
    focused = fn;
    $("#files .method[aria-current=true]")?.setAttribute("aria-current", "false");
    if (focused) $(`#files .chosen + .children .method[data-fn="${focused.index}"]`)?.setAttribute("aria-current", "true");
    if (hunk) {
        for (const other of hunks) other.highlighted = other === hunk;
        if (markdown) return;
        highlight.forEach((collection, side) => {
            const numbers = current.rows.slice(hunk.start, hunk.end).filter(row => changed(row, side)).map(row => row.lines[side]);
            collection.set(numbers.map(n => ({
                range: new monaco.Range(n, 1, n, 1), options: {isWholeLine: true, marginClassName: "current-hunk"}
            })));
        });
    }
}

function jump(index, fn = null, showLeadingFold = false) {
    if (!hunks.length) return;
    active = (index + hunks.length) % hunks.length;
    if (markdown) {
        const target = rowTop(hunks[active].start);
        setScroll(!active && target < preview.clientHeight * 0.7 ? 0 : target - 6 * rowHeight());
        updatePosition();
        return;
    }
    const target = positions[hunks[active].start];
    const start = fn ? positions[fn.context] : target - 7;
    const distant = fn && (current.rows[fn.context].fold || (target - start + 2) * rowHeight() > rail.clientHeight);
    const top = distant ? target - (fn.header - fn.context) - 4 : showLeadingFold && start === 1 && folds[0]?.start === 0 ? 0 : start;
    setScroll(top * rowHeight());
    updatePosition(false, fn);
}

function goFunction(fn) {
    const index = hunks.findIndex(h => h.end > fn.context && h.start < fn.end);
    if (index >= 0) jump(index, fn);
    else {
        setScroll(positions[fn.context] * rowHeight());
        updatePosition(true);
    }
    console.debug("Git Review", current.path, fn.name, {first: fn.first, last: fn.last, change: index + 1});
}

function ruler() {
    if (!current?.rows?.length) return;
    markdown?.measure(preview);
    pinned = null;
    const percentPerPixel = 100 / height();
    const scale = percentPerPixel * rowHeight();
    tip.hidden = true;
    $("#functions").replaceChildren();
    for (const fn of scopes) {
        const label = `${fn.name}()  ·  ${fn.first}–${fn.last}`;
        const button = document.createElement("button");
        button.className = "scope";
        button.setAttribute("aria-label", label);
        button.style.top = fn.top * scale + "%";
        button.style.height = `max(2px, calc(${(fn.bottom - fn.top) * scale}% - 2px))`;
        button.onpointerenter = button.onfocus = () => {
            tip.textContent = label;
            tip.hidden = false;
            tip.style.top = clamp(button.offsetTop - tip.offsetHeight / 2, 0, rail.clientHeight - tip.offsetHeight) + "px";
        };
        button.onpointerleave = button.onblur = () => tip.hidden = true;
        button.onclick = () => goFunction(fn);
        fn.button = button;
        $("#functions").append(button);
    }
    const marks = [];
    for (const side of [0, 1]) {
        let start = -1;
        current.rows.forEach((row, i) => {
            if (!changed(row, side)) return;
            if (start < 0) start = i;
            const next = current.rows[i + 1];
            if (next && changed(next, side)) return;
            const size = (rowTop(i + 1) - rowTop(start)) * percentPerPixel;
            marks.push(`<i class="tick ${side ? "new" : ""}" style="top:${rowTop(start) * percentPerPixel}%;height:${size}%"></i>`);
            start = -1;
        });
    }
    $("#markers").innerHTML = marks.join("");
    updatePosition();
}

const codeLanguages = new Set(monaco.languages.getLanguages().map(lang => lang.id));

function preparePreview(file) {
    const available = file?.lang === "markdown" && Boolean(file.rows?.length);
    $("#mdModes").hidden = !available;
    $(".toggles").hidden = available;
    $("#mdRead").setAttribute("aria-pressed", readMarkdown);
    $("#mdSource").setAttribute("aria-pressed", !readMarkdown);
    $("#full").textContent = available ? "Весь текст" : "Весь код";
    $("#compact").title = available ? "Контекст правок с сохранением целых блоков Markdown" : "До 20 строк вокруг правки в пределах функции";
    markdown = available && readMarkdown ? new monaco.MarkdownView(file.rows, (text, id) =>
        codeLanguages.has(id) ? monaco.editor.tokenize(text, id) : []) : null;
    preview.replaceChildren();
    preview.hidden = !markdown;
    $(".compare").classList.toggle("reading", !!markdown);
    rail.setAttribute("aria-controls", markdown ? "mdPreview" : standalone ? "right" : "left right");
}

function releaseModels() {
    panes.forEach(editor => {
        const previous = editor.getModel();
        editor.setModel(null);
        previous?.dispose();
    });
}

function openFile(file, keep = false) {
    const first = markdown ? markdown.rowAt(scrollTop()) : shown[Math.floor(scrollTop() / rowHeight())];
    if (current && current !== file) delete current.rows;
    $("#message").hidden = true;
    $("#copy").disabled = false;
    if (!keep) {
        unfolded.clear();
        file.expanded = true;
    }
    current = file;
    const [minus, plus] = count(file);
    const rev = revisions[selected];
    const parent = (selected ? rev.parent : head).slice(0, 9);
    const title = $("h1");
    title.title = file.previous ? file.previous + " → " + file.path : file.path;
    title.innerHTML = fileIcon(file.ext) + `<span id="filename"><bdi>${pathLabel(file.path, true)}</bdi></span>`;
    $("#before").innerHTML = icon("revision") + (selected ? (rev.parent ? "Родитель" : "Пустая версия") : (head ? "HEAD" : "Пустая версия")) +
        `<span class="hash">${parent}</span><span class="spacer"></span><span class="minus">−${minus}</span>`;
    $("#after").innerHTML = (selected ? icon("revision") + `Коммит <span class="hash">${rev.hash.slice(0, 9)}</span>` : icon("edit") + "Рабочая копия") +
        `<span class="spacer"></span><span class="plus">+${plus}</span>`;
    $("#eol").textContent = file.eol[1] ? "UTF-8 · " + file.eol[1] : "";
    ignore.disabled = ignoreComments.disabled = !file.isCode || !file.rows;
    $("#lang").textContent = {c: "C", cpp: "C++", markdown: "Markdown", plaintext: "Текст"}[file.lang];
    listFiles();
    if (!file.rows || !file.rows.length) {
        clearViewer(file.note || "Файл пуст", false);
        return;
    }
    preparePreview(file);
    analyze();
    const status = [];
    if (file.note) status.push(file.note);
    if (file.previous) status.push(file.previous + " → " + file.path);
    if (compact) status.push("Свёрнуто блоков · " + folds.length);
    if (ignore.checked && file.formatting) status.push("Пропущено правок форматирования · " + file.formatting);
    if (ignoreComments.checked && file.comments) status.push("Пропущено правок комментариев · " + file.comments);
    $("#status").textContent = status.join("    /    ");
    active = 0;
    syncing = true;
    if (markdown) {
        releaseModels();
        preview.innerHTML = markdown.html();
        setScroll(0);
    } else {
        // Пока открыт предпросмотр, ширина окна и высота строки могли измениться.
        const options = {...dimensions(), padding: padding()};
        panes.forEach((editor, side) => {
            if (standalone && !side) return;
            editor.updateOptions(options);
            paint(editor, side);
        });
    }
    syncing = false;
    ruler();
    if (keep) {
        setScroll(rowTop(first ?? 0) ?? height());
        updatePosition(true);
    } else jump(0, current.rows[hunks[0]?.start]?.fn, true);
    console.debug("Git Review", rev.hash || "Рабочая копия", file.path, {plus, minus, blocks: hunks.length, functions: scopes.length, compact, folds: folds.length});
}

function clearViewer(message, reset = true) {
    preparePreview(null);
    if (reset) {
        current = null;
        for (const id of ["h1", "#before", "#after", "#lang", "#eol"]) $(id).replaceChildren();
        ignore.disabled = ignoreComments.disabled = $("#copy").disabled = true;
    }
    pinned = focused = null;
    $("#functions").replaceChildren();
    $("#markers").replaceChildren();
    $(".pinned").replaceChildren();
    hunks = []; scopes = []; shown = []; folds = []; positions = [0];
    $(".pinned").hidden = tip.hidden = true;
    $("#position").textContent = $("#status").textContent = "";
    $("#prev").disabled = $("#next").disabled = true;
    $("#message").textContent = message;
    $("#message").hidden = false;
    syncing = true;
    releaseModels();
    syncing = false;
}

async function request(path, method = "GET") {
    const response = await fetch(path, {method});
    if (!response.ok) throw new Error((await response.text()).trim());
    return response.json();
}

function report(error) {
    console.error("Git Review", error);
    $("#monitor").textContent = "Ошибка обновления";
    $("#monitor").classList.add("error");
    $("#refresh").title = error.message + "\nНажмите для повторной проверки";
    $("#status").textContent = error.message;
}

function prepare(files) {
    for (const file of files) {
        file.functions ??= [];
        file.functions.forEach((fn, i) => fn.index = i);
        file.lang ||= "plaintext";
        file.isCode = file.lang === "c" || file.lang === "cpp";
        const ext = file.path.split(".").at(-1).toLowerCase();
        file.ext = file.lang === "plaintext" ? "txt" : ext.startsWith("h") ? "h" : file.lang;
        file.expanded = false;
    }
    return files;
}

// Сервер хранит сводку списка. Оба исходника получает только выбранная вкладка.
async function showFile(file, fn = null, keep = false) {
    const serial = ++pending;
    const rev = revisions[selected];
    const query = new URLSearchParams({commit: rev.hash, id: file.id});
    try {
        if (!file.rows) {
            const doc = await request("file?" + query);
            if (serial !== pending) return;
            if (doc) {
                file.rows = doc.rows.map(([left, right, mask]) => {
                    const lines = [left, right], text = [doc.lines[0][left - 1], doc.lines[1][right - 1]];
                    let code;
                    if (doc.codeEnd[0]?.[left] != null || doc.codeEnd[1]?.[right] != null) {
                        code = text.map((value, side) => {
                            const end = doc.codeEnd[side]?.[lines[side]];
                            return end === -1 ? null : value.slice(0, end);
                        });
                    }
                    return {lines, text, code, mask};
                });
                for (const scope of file.functions) {
                    for (let i = scope.context; i < scope.end; i++) file.rows[i].fn = scope;
                }
            }
        }
        if (file !== current || !fn) openFile(file, keep);
        if (fn && file.rows) goFunction(fn);
        if (!keep) $("#files .method[aria-current=true]")?.scrollIntoView({block: "nearest"});
    } catch (error) {
        if (serial !== pending) return;
        report(error);
        clearViewer(error.message);
    }
}

function markSelection() {
    document.querySelectorAll(".local, .commit").forEach((item, i) => {
        item.classList.toggle("chosen", i === selected);
        item.setAttribute("aria-pressed", i === selected);
    });
}

async function select(index, preserve = false) {
    const serial = ++pending;
    const rev = revisions[index];
    const old = preserve ? current : null;
    selected = index;
    if (!preserve) {
        search.value = "";
        $("#files").scrollTop = 0;
    }
    markSelection();
    if (index && !rev.files) {
        clearViewer("Сравнение версий…");
        $("#files").replaceChildren();
        $("#total").textContent = "…";
        $("#totals").replaceChildren();
        try {
            const files = await request("files?commit=" + rev.hash);
            if (serial !== pending) return;
            rev.files = prepare(files);
        } catch (error) {
            if (serial === pending) {
                clearViewer(error.message);
                report(error);
            }
            return;
        }
    }
    listFiles();
    if (!rev.files.length) {
        clearViewer(index ? "Нет изменений относительно первого родителя" : "Нет локальных изменений");
        return;
    }
    const last = old && rev.files.find(f => f.path === old.path);
    if (last && last === old) {
        const hash = $("#before .hash");
        if (hash) hash.textContent = head.slice(0, 9);
        return;
    }
    const file = last || rev.files.find(f => f.lang !== "plaintext" && !f.note) || rev.files[0];
    await showFile(file, null, Boolean(last));
}

function renderCommits() {
    const list = $("#commits");
    const pos = list.scrollTop;
    list.replaceChildren();
    $("#local .count").textContent = revisions[0].files.length;
    $("#ahead").textContent = revisions.length - 1;
    const format = new Intl.DateTimeFormat("ru", {dateStyle:"short", timeStyle:"short"});
    let index = 1;
    function more() {
        const end = Math.min(revisions.length, index + 100);
        for (;index < end;index++) {
            const i = index, rev = revisions[i];
            const button = document.createElement("button");
            button.className = "commit";
            button.textContent = rev.title || "Без описания";
            if (rev.body) {
                button.title = rev.body;
                const body = document.createElement("span");
                body.className = "body";
                body.textContent = rev.body;
                button.append(body);
            }
            const details = document.createElement("span");
            details.className = "details flex";
            details.innerHTML = `<span class="hash">${rev.hash.slice(0, 9)}</span><i class="dot"></i>${format.format(rev.time * 1000)}`;
            button.append(details);
            button.onclick = () => select(i);
            list.append(button);
        }
        markSelection();
    }
    do more(); while (index <= selected && index < revisions.length);
    list.onscroll = () => {
        if (index < revisions.length && list.scrollTop + list.clientHeight >= list.scrollHeight - 100) more();
    };
    list.scrollTop = pos;
}

async function refresh() {
    const serial = ++refreshID;
    try {
        const s = await request("state");
        if (serial !== refreshID || !s.monitor) return;
        if (s.error) throw new Error(s.error);
        const initial = !$(".repo").title;
        standalone = !!s.standalone;
        document.body.classList.toggle("standalone", standalone);
        const hash = revisions[selected]?.hash;
        const previous = new Map(revisions[0].files.map(file => [file.path, file]));
        const local = prepare(s.files || []).map(file => {
            const old = previous.get(file.path);
            if (old?.id === file.id) return old;
            file.expanded = old?.expanded || false;
            return file;
        });
        const oldRev = revisions[selected];
        revisions = [{hash: "", files: local}, ...(s.commits || [])];
        selected = Math.max(0, revisions.findIndex(rev => rev.hash === hash));
        if (selected && oldRev?.files) revisions[selected].files = oldRev.files;
        if (initial && !local.length && revisions.length > 1) selected = 1;
        head = s.head;
        document.title = (standalone ? local[0].path : s.repo) + " · Git Review";
        $(".repo").title = $("#repoName").textContent = s.repo;
        $("#branchName").textContent = s.branch === "(detached)" ? s.head.slice(0,9) : s.branch;
        $(".remote").textContent = s.upstream || "все удалённые ветки";
        $(".branch").title = s.upstream || "Нет upstream. Показаны коммиты, отсутствующие во всех удалённых ветках.";
        $("#monitor").classList.remove("error");
        $("#monitor").textContent = s.monitor === "watch" ? "Наблюдение" : "Периодическая проверка";
        $("#refresh").title = standalone ? "Перечитать документ" : "Обновить список из Git";
        renderCommits();
        if (selected && revisions[selected].hash === hash && oldRev.files) return;
        await select(selected, !initial && !selected && !hash);
    } catch (error) {
        report(error);
        if (!current) clearViewer(error.message);
    }
}

$("#local").onclick = () => select(0);
$("#refresh").onclick = async () => {
    try { await request("refresh", "POST"); await refresh(); }
    catch (error) {report(error)}
};
$("#files").onclick = async event => {
    const button = event.target.closest("button");
    if (!button) return;
    const entry = button.closest(".entry");
    const file = revisions[selected].files[entry.dataset.index];
    if (button.classList.contains("expand")) {
        const children = entry.querySelector(".children");
        file.expanded = children.hidden;
        if (file.expanded && !children.childElementCount) listFiles();
        else {
            children.hidden = !file.expanded;
            button.setAttribute("aria-expanded", file.expanded);
        }
        return;
    }
    if (button.classList.contains("method")) {
        const fn = file.functions[Number(button.dataset.fn)];
        await showFile(file, fn);
    } else await showFile(file);
    if (mobile.matches) $("main").classList.add("wide");
};
search.oninput = listFiles;
ignore.onchange = ignoreComments.onchange = () => {
    unfolded.clear();
    if (current?.rows) openFile(current, true);
};
function toggleMarkdown() {
    if ($("#mdModes").hidden) return;
    const index = active;
    readMarkdown = !readMarkdown;
    unfolded.clear();
    openFile(current, true);
    jump(index);
}
$("#mdSource").onclick = () => { if (readMarkdown) toggleMarkdown(); };
$("#mdRead").onclick = () => { if (!readMarkdown) toggleMarkdown(); };
preview.onscroll = () => {
    if (!markdown || preview.scrollTop === previewTop) return;
    previewTop = preview.scrollTop;
    updatePosition(true);
};
preview.onclick = event => {
    const fold = event.target.closest(".md-fold");
    if (fold) {
        unfolded.add(Number(fold.dataset.start));
        openFile(current, true);
        return;
    }
    const link = event.target.closest("[data-anchor]");
    if (!link) return;
    const side = link.closest(".md-body").matches(":first-child") ? 1 : 2;
    try {
        const name = decodeURIComponent(link.dataset.anchor).toLowerCase();
        const heading = preview.querySelector(`.md-body:nth-child(${side}) [data-heading="${CSS.escape(name)}"]`);
        if (heading) heading.scrollIntoView({block: "start"});
    } catch (error) {
        console.warn("Некорректная ссылка Markdown", error);
    }
};
preview.onkeydown = event => {
    if (event.key === "Enter" && event.target.matches("[data-anchor]")) event.target.click();
};
for (const mode of [$("#full"), $("#compact")]) {
    mode.onclick = () => {
        if (mode.getAttribute("aria-pressed") === "true") return;
        compact = mode.id === "compact";
        $("#full").setAttribute("aria-pressed", !compact);
        $("#compact").setAttribute("aria-pressed", compact);
        unfolded.clear();
        if (!current?.rows) return;
        const index = active;
        const fn = focused;
        openFile(current, true);
        jump(index, fn, true);
    };
}
$("#prev").onclick = () => jump(active - 1);
$("#next").onclick = () => jump(active + 1);
$("#theme").onclick = () => {
    setTheme(!document.documentElement.classList.contains("dark"));
    pinned = null;
    updatePosition();
};
$("#sidebar").onclick = () => $("main").classList.toggle("wide");
$(".viewer").onpointerdown = event => {
    if (mobile.matches && !event.target.closest("#sidebar")) $("main").classList.add("wide");
};
$("#copy").onclick = async function() {
    try {
        await navigator.clipboard.writeText(current.path);
        this.innerHTML = icon("ok");
        setTimeout(() => this.innerHTML = icon("duplicate"), 1300);
    } catch (error) {
        console.warn("Не удалось скопировать путь", error);
        window.prompt("Скопируйте путь вручную", current.path);
    }
};
const help = $("dialog");
$("#shortcuts").onclick = () => help.showModal();
$("#dismiss").onclick = () => help.close();
$("#licenses").onclick = async () => {
    try {
        const response = await fetch("licenses.txt");
        if (!response.ok) throw new Error(`HTTP ${response.status}`);
        $("#notices pre").textContent = await response.text();
        $("#notices").showModal();
    } catch (error) {
        report(error);
    }
};
$("#closeNotices").onclick = () => $("#notices").close();

function layout() {
    if (markdown) {
        panes.forEach(editor => editor.layout());
        ruler();
        return;
    }
    if (!current?.rows) {panes.forEach(editor => editor.layout()); return;}
    const line = scrollTop() / mainPane().getOption(monaco.editor.EditorOption.lineHeight);
    syncing = true;
    panes.forEach(editor => {
        editor.updateOptions({...dimensions(), padding: padding()});
        editor.layout();
    });
    setScroll(line * rowHeight());
    ruler();
}

function draggable(el, begin, move) {
    el.onpointerdown = event => {
        if (event.button !== 0) return;
        event.preventDefault();
        el.setPointerCapture(event.pointerId);
        begin(event);
    };
    el.onpointermove = event => {
        if (el.hasPointerCapture(event.pointerId)) move(event);
    };
}

let drag;
function dragTo(event) {
    const delta = event.clientY - drag.y;
    if (Math.abs(delta) < 2 && !drag.moved) return;
    drag.moved = true;
    setScroll(drag.start + delta * height() / rail.clientHeight);
    updatePosition(true);
}
draggable(rail, event => {
    drag = {y: event.clientY, start: scrollTop(), moved: false};
}, dragTo);
rail.onpointerup = event => {
    if (!drag || drag.moved) return;
    const position = (event.clientY - rail.getBoundingClientRect().top) / rail.clientHeight * height();
    const index = hunks.findIndex(h => position >= rowTop(h.start) - 3 && position <= rowTop(h.end) + 3);
    if (index >= 0) return jump(index);
    setScroll(position - rail.clientHeight / 2);
    updatePosition(true);
};
$(".ruler").onwheel = event => {
    event.preventDefault();
    setScroll(scrollTop() + event.deltaY);
    updatePosition(true);
};
rail.onkeydown = event => {
    const top = scrollTop();
    const scroll = {Home: 0, End: scrollLimit(), ArrowUp: top - rowHeight(), ArrowDown: top + rowHeight(),
        PageUp: top - rail.clientHeight, PageDown: top + rail.clientHeight};
    if (event.altKey || !(event.key in scroll)) return;
    event.preventDefault();
    setScroll(scroll[event.key]);
    updatePosition(true);
};
for (const [id, horizontal] of [["#resize", true], ["#split", false]]) {
    const el = $(id);
    const sidebar = $("aside");
    const adjust = value => {
        if (horizontal) $("main").style.setProperty("--sidebar", clamp(value, 286, innerWidth * .48) + "px");
        else sidebar.style.setProperty("--history", clamp(value, 150, sidebar.clientHeight - 160) + "px");
    };
    const resize = event => adjust(horizontal ? event.clientX : event.clientY - sidebar.getBoundingClientRect().top);
    draggable(el, resize, resize);
    el.onkeydown = event => {
        const delta = horizontal ? {ArrowLeft: -16, ArrowRight: 16} : {ArrowUp: -16, ArrowDown: 16};
        if (!(event.key in delta)) return;
        event.preventDefault();
        adjust((horizontal ? sidebar.offsetWidth : $(".history").offsetHeight) + delta[event.key]);
    };
    el.ondblclick = () => horizontal ? $("main").style.removeProperty("--sidebar") : sidebar.style.removeProperty("--history");
}

document.addEventListener("keydown", event => {
    if (!help.open && markdown && (event.ctrlKey || event.metaKey) && event.code === "KeyF") {
        event.preventDefault();
        const cell = event.target.closest(".md-body") || window.getSelection()?.anchorNode?.parentElement?.closest(".md-body");
        const left = current.change === "deleted" || (current.change !== "added" && cell?.matches(":first-child"));
        const side = standalone || !left ? 1 : 0;
        toggleMarkdown();
        panes[side].focus();
        panes[side].trigger("keyboard", "actions.find", {});
        return;
    }
    if (help.open || event.ctrlKey || event.metaKey) return;
    if (event.altKey && ["ArrowUp", "ArrowDown"].includes(event.key)) {
        jump(active + (event.key === "ArrowUp" ? -1 : 1));
    } else if (event.target === search) {
        if (event.key === "Escape") {
            search.value = "";
            search.blur();
            listFiles();
        } else if (event.key === "Enter") {
            const entry = $("#files .entry");
            const match = entry?.querySelector(".method");
            const path = entry?.querySelector(".file");
            if (match && !path.title.toLowerCase().includes(search.value.trim().toLowerCase())) match.click();
            else path?.click();
        }
        else return;
    } else if (event.target.closest(".find-widget") || event.altKey) return;
    else if (event.code === "KeyF") ignore.click();
    else if (event.code === "KeyC") ignoreComments.click();
    else if (event.code === "KeyM") toggleMarkdown();
    else if (!standalone && event.code === "KeyB") $("#sidebar").click();
    else if (event.key === "?") help.showModal();
    else if (!standalone && event.key === "/") {
        $("main").classList.remove("wide");
        search.focus();
        search.select();
    } else return;
    event.preventDefault();
    event.stopPropagation();
}, true);

$("main").classList.toggle("wide", mobile.matches);
mobile.onchange = event => $("main").classList.toggle("wide", event.matches);
setTheme(false);
clearViewer("Чтение репозитория…");
new ResizeObserver(layout).observe($(".compare"));
const events = new EventSource("events");
events.onmessage = refresh;
events.onerror = () => report(new Error("Связь с Git Review прервана, ожидаем подключения…"));
window.addEventListener("pagehide", () => events.close());
window.addEventListener("pageshow", event => {if (event.persisted) location.reload()});
