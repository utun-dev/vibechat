import MarkdownIt from "markdown-it";

// Документы из Git могут содержать произвольный HTML. В WebView выводим только
// разметку парсера, не загружаем картинки и не передаём управление внешним ссылкам.
const md = new MarkdownIt({html: false});
const escape = md.utils.escapeHtml;
const rules = md.renderer.rules;
rules.link_open = (tokens, i) => {
    const target = escape(tokens[i].attrGet("href") || "");
    const anchor = target.startsWith("#") ? ` data-anchor="${target.slice(1)}" role="link" tabindex="0"` : "";
    return `<span class="md-link" title="${target}"${anchor}>`;
};
rules.link_close = () => "</span>";
rules.image = (tokens, i) => {
    const alt = escape(tokens[i].content || "Изображение");
    return `<span class="md-image" title="${escape(tokens[i].attrGet("src") || "")}">▧ ${alt}</span>`;
};

const aliases = new Map(Object.entries({
    "c++": "cpp", h: "cpp", hpp: "cpp", cc: "cpp", cxx: "cpp", sh: "shell", bash: "shell",
    zsh: "shell", ps1: "powershell", cmd: "bat", py: "python", js: "javascript", json: "javascript",
    ts: "typescript", yml: "yaml", kt: "kotlin", rs: "rust", conf: "ini"
}));
const colors = new Set(["comment", "keyword", "number", "string", "type", "tag", "attribute", "variable", "regexp"]);

function colorLine(line, tokens) {
    if (!tokens?.length) return escape(line);
    return tokens.map(({offset, type}, i) => {
        const part = escape(line.slice(offset, tokens[i + 1]?.offset));
        const name = type.split(".")[0];
        return colors.has(name) ? `<span class="md-${name}">${part}</span>` : part;
    }).join("");
}

function mark(env, line) {
    return env.rows[env.map[line]]?.mask & (1 << env.side);
}

rules.fence = rules.code_block = (tokens, i, options, env) => {
    const token = tokens[i];
    const label = token.info.trim().split(/\s+/)[0];
    const id = label.toLowerCase();
    const code = token.content.replace(/\n$/, "");
    const colors = id ? env.tokenize(code, aliases.get(id) || id) : [];
    const [start, end] = token.map;
    const fenced = token.type === "fence";
    const body = token.content ? code.split("\n") : [];
    const header = fenced && (mark(env, start) || (end > start + 1 + body.length && mark(env, end - 1)));
    const lines = body.map((line, n) => {
        const index = start + Number(fenced) + n;
        const change = mark(env, index) ? " md-change" : "";
        return `<span class="md-code-line${change}" data-row="${env.map[index]}">${colorLine(line, colors[n])}</span>`;
    });
    return `<div class="md-code"><div class="md-label${header ? " md-change" : ""}">${escape(label || "Код")}</div>` +
        `<pre><code>${lines.join("\n")}</code></pre></div>`;
};

// Сопоставляем строки парсера с общей сеткой Git. Вложенным элементам (строкам
// таблицы, пунктам списка) даём собственные метки вместо заливки всего блока.
function blocks(rows, side, tokenize) {
    const map = [], lines = [];
    rows.forEach((row, i) => {
        if (row.lines[side]) {
            map.push(i);
            lines.push(row.text[side]);
        }
    });
    const env = {map, rows, side, tokenize};
    const tokens = md.parse(lines.join("\n"), env);
    const result = [];
    for (let i = 0; i < tokens.length; i++) {
        const token = tokens[i];
        if (!token.map) continue;
        const [first, stop] = token.map;
        const start = map[first], end = map[stop - 1] + 1;
        if (token.level === 0) {
            let last = i + 1;
            if (token.nesting === 1) {
                while (last < tokens.length && tokens[last].level > 0) last++;
                last++;
            }
            result.push({start, end, side, env, tokens: tokens.slice(i, last)});
        }
        if (!["heading_open", "paragraph_open", "list_item_open", "tr_open", "hr"].includes(token.type) || token.hidden) continue;
        if (token.type === "heading_open") {
            const slug = tokens[i + 1].content.toLowerCase().replace(/[^\p{L}\p{N}\s_-]/gu, "").trim().replace(/\s+/g, "-");
            token.attrSet("data-heading", slug);
        }
        token.attrSet("data-row", String(start));
        // В плотном списке парсер скрывает обёртку абзаца. Его продолжение относится к пункту.
        let limit = stop;
        if (token.type === "list_item_open") {
            const paragraph = tokens[i + 1];
            limit = paragraph.type === "paragraph_open" && paragraph.hidden ? paragraph.map[1] : first + 1;
        }
        for (let line = first; line < limit; line++) {
            if (mark(env, line)) {
                token.attrJoin("class", "md-change");
                break;
            }
        }
    }
    return result;
}

// У двух версий могут отличаться границы абзацев. Объединяем только
// пересекающиеся диапазоны, чтобы следующие блоки начинались на одной высоте.
export class MarkdownView {
    constructor(rows, tokenize) {
        this.rows = rows;
        this.groups = [];
        const all = [...blocks(rows, 0, tokenize), ...blocks(rows, 1, tokenize)].sort((a, b) => a.start - b.start);
        for (const block of all) {
            let group = this.groups.at(-1);
            if (!group || block.start >= group.end) {
                group = {start: block.start, end: block.end, sides: [[], []]};
                this.groups.push(group);
            }
            group.end = Math.max(group.end, block.end);
            group.sides[block.side].push(block);
        }
        this.offsets = new Float64Array(rows.length + 1);
    }

    // Не разрезаем таблицы, списки и ограждённые блоки по границе контекста.
    keepBlocks(keep) {
        for (const {start, end} of this.groups) {
            for (let i = start; i < end; i++) {
                if (!keep[i]) continue;
                keep.fill(true, start, end);
                break;
            }
        }
    }

    html() {
        const sections = [];
        let group = 0;
        for (let i = 0; i < this.rows.length;) {
            const fold = this.rows[i].fold;
            if (fold) {
                sections.push(`<button class="md-fold" data-start="${i}">⋯ Показать скрытые строки (${fold.end - i})</button>`);
                i = fold.end;
                while (this.groups[group]?.start < i) group++;
                continue;
            }
            const pair = this.groups[group]?.start === i ? this.groups[group++] : null;
            // Неизменившиеся пустые строки уже учтены отступами абзацев.
            if (!pair && !this.rows[i].mask) {
                i++;
                continue;
            }
            const cells = [0, 1].map(side => {
                const content = pair?.sides[side].map(b => md.renderer.render(b.tokens, md.options, b.env)).join("");
                const blank = this.rows[i].mask & (1 << side) ? '<div class="md-change md-blank"></div>' : "";
                return `<div class="md-body">${content || blank}</div>`;
            });
            sections.push(`<section class="md-pair" data-start="${i}">${cells.join("")}</section>`);
            i = pair ? pair.end : i + 1;
        }
        return sections.join("");
    }

    // В отличие от редактора высоту определяет вёрстка. Пересчитываем шкалу
    // при смене ширины, но не при каждом событии прокрутки.
    measure(root) {
        const offsets = this.offsets;
        offsets.fill(-1);
        offsets[0] = 0;
        const top = root.getBoundingClientRect().top - root.scrollTop;
        for (const el of root.querySelectorAll("[data-start],[data-row]")) {
            const i = Number(el.dataset.start ?? el.dataset.row);
            if (offsets[i] < 0) offsets[i] = el.getBoundingClientRect().top - top;
        }
        offsets[this.rows.length] = root.lastElementChild?.getBoundingClientRect().bottom - top || root.scrollHeight;
        let lo = 0;
        for (let hi = 1; hi < offsets.length; hi++) {
            if (offsets[hi] < 0) continue;
            offsets[hi] = Math.max(offsets[hi], offsets[lo]);
            const step = (offsets[hi] - offsets[lo]) / (hi - lo);
            for (let i = lo + 1; i < hi; i++) offsets[i] = offsets[lo] + (i - lo) * step;
            lo = hi;
        }
    }

    rowAt(y) {
        let start = 0, end = this.rows.length;
        while (start + 1 < end) {
            const mid = (start + end) >> 1;
            if (this.offsets[mid] <= y) start = mid;
            else end = mid;
        }
        return start;
    }
}
