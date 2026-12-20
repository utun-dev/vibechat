import assert from "node:assert/strict";
import test from "node:test";
import {MarkdownView} from "./web/markdown.mjs";

function compare(lines, tokenize = () => []) {
    const n = [0, 0];
    const rows = lines.map(text => {
        const lines = text.map((v, i) => v == null ? 0 : ++n[i]);
        const mask = text[0] === text[1] ? 0 : Number(!!lines[0]) + 2 * Number(!!lines[1]);
        return {text, lines, mask};
    });
    return new MarkdownView(rows, tokenize);
}

test("Markdown · выравнивание при вставке и разрыве абзаца", () => {
    const view = compare([["# A", "# A"], ["", ""], ["one", "one"], [null, ""], ["two", "two"], ["", ""],
        [null, "## Вставка"], [null, ""], ["- item", "- item"]]);
    assert.deepEqual(view.groups.map(g => [g.start, g.end]), [[0, 1], [2, 5], [6, 7], [8, 9]]);
    const html = view.html();
    assert.match(html, /<h2 [^>]*class="md-change">Вставка<\/h2>/);
    assert.equal(html.match(/<li /g).length, 2);
    assert.match(html, /<div class="md-body"><\/div><div class="md-body"><h2/);
});

test("Markdown · подсветка строки таблицы и C++", () => {
    const view = compare([["A|B", "A|B"], ["--|--", "--|--"], ["x|1", "x|2"], ["", ""],
        ["```c++", "```c++"], ["int x;", "int y;"], ["```", "```"]], (text, id) => {
        assert.equal(id, "cpp");
        return [[{offset: 0, type: "keyword.cpp"}, {offset: 3, type: "identifier.cpp"}]];
    });
    const output = view.html();
    assert.equal(output.match(/<tr [^>]*class="md-change"/g).length, 2);
    assert.equal(output.match(/class="md-code-line md-change"/g).length, 2);
    assert.match(output, /<span class="md-keyword">int<\/span> y;/);
    const keep = [false, false, true, false, false, true, false];
    view.keepBlocks(keep);
    assert.deepEqual(keep, [true, true, true, false, true, true, true]);
});

test("Markdown · продолжение пункта и незакрытый блок кода", () => {
    const view = compare([["- один", "- один"], ["  два", "  три"], ["- четыре", "- четыре"], ["", ""],
        ["```c", "```c"], ["x", "y"]]);
    const html = view.html();
    assert.equal(html.match(/<li [^>]*class="md-change"/g).length, 2);
    assert.doesNotMatch(html, /md-label md-change/);
    assert.doesNotMatch(compare([[null, "```"]]).html(), /undefined/);
});

test("Markdown · обычный текст, код, ссылки и картинки не запускают HTML", () => {
    const input = ['<script>alert(1)</script>', "", "![alt](https://test.invalid/image)", "",
        '[test](https://test.invalid/)', "", '```html', '<img src=x onerror="alert(1)">', '```'];
    const html = compare(input.map(line => [null, line])).html();
    assert.doesNotMatch(html, /<(?:script|img|a|iframe)\b/i);
    assert.match(html, /&lt;script&gt;/);
    assert.match(html, /&lt;img src=x/);
});

test("Markdown · скрытый фрагмент не сдвигает следующие блоки", () => {
    const view = compare([["hidden", "hidden"], ["", ""], ["*x*", "**y**"]]);
    view.rows[0].fold = {start: 0, end: 2};
    const output = view.html();
    assert.doesNotMatch(output, /hidden/);
    assert.match(output, /md-fold/);
    assert.match(output, /<em>x<\/em>/);
    assert.match(output, /<strong>y<\/strong>/);
});
