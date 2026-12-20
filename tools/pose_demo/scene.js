"use strict";
const $ = id => document.getElementById(id);
const clips = JSON.parse($("data").textContent);
$("data").remove();
const video = $("video"), canvas = $("orbit"), ctx = canvas.getContext("2d");
const palettes = [
    {solid:"#53dfca", light:"#b7fff2", dark:"#127c79"},
    {solid:"#ffa563", light:"#ffe4bc", dark:"#bc5732"}
];
let clip, track, frameIndex = -1, camera = 0;
let width = 0, height = 0, az = 0, pitch = 0, zoom = 1, grid = true, mediaURL;
const clamp = (x, a, b) => Math.min(b, Math.max(a, x));
const rad = Math.PI / 180;
const byIndex = (a, b, t) => a.map((v, i) => v + (b[i] - v) * t);

function label(id, value) {
    if ($(id).textContent !== value) $(id).textContent = value;
}
function toggle(id, state) {
    $(id).setAttribute("aria-pressed", String(state));
}
function error(text) {
    label("notice", text);
    $("notice").hidden = false;
    console.error(text);
}
function line(a, b, color, size = 1) {
    ctx.strokeStyle = color;
    ctx.lineWidth = size;
    ctx.beginPath();
    ctx.moveTo(a.x, a.y);
    ctx.lineTo(b.x, b.y);
    ctx.stroke();
}
function circle(p, r, color, stroke = false) {
    ctx.beginPath();
    ctx.arc(p.x, p.y, r, 0, 2 * Math.PI);
    if (stroke) {
        ctx.lineWidth = 1.4;
        ctx.strokeStyle = color;
        ctx.stroke();
    } else {
        ctx.fillStyle = color;
        ctx.fill();
    }
}

function projection() {
    // Ортонормированный базис виртуальной камеры, затем перспективное деление. Точка (0,0,0) всегда в центре.
    const ca = Math.cos(az), sa = Math.sin(az), sb = Math.sin(pitch), cb = Math.cos(pitch);
    const scale = Math.min(width * .405, height * .38) * zoom;
    return ([x, y, z]) => {
        const d = sa * x - ca * y;
        const depth = d * cb + z * sb;
        const k = scale / Math.max(.25, 1 - depth / 5.2);
        return {x:width / 2 + k * (ca * x + sa * y), y:height / 2 + k * (d * sb - z * cb), d:depth, k};
    };
}

function drawGrid(project, floor) {
    const c = project([0, 0, floor]), origin = project([0, 0, 0]);
    ctx.save();
    for (let i = -10; i <= 10; i++) {
        const pos = i * .25;
        const col = i === 0 ? "#53677a" : (i % 2 === 0 ? "#3d506466" : "#33435655");
        line(project([pos, -2.5, floor]), project([pos, 2.5, floor]), col);
        line(project([-2.5, pos, floor]), project([2.5, pos, floor]), col);
    }
    ctx.setLineDash([3, 5]);
    line(origin, c, "#a9bace66");
    ctx.setLineDash([]);
    circle(c, 3, "#a1b4c6");
    ctx.restore();
}

function axes(project) {
    const colors = ["#ff907c", "#8ce5b5", "#80b5fc"];
    const letters = "XYZ";
    const origin = project([0, 0, 0]), pos = {x:53, y:height - 52};
    ctx.save();
    ctx.font = "600 11px system-ui";
    ctx.textAlign = "center";
    ctx.textBaseline = "middle";
    for (let i = 0; i < 3; i++) {
        const world = [0, 0, 0];
        world[i] = 1;
        const p = project(world);
        const dx = (p.x - origin.x) / p.k, dy = (p.y - origin.y) / p.k;
        if (Math.hypot(dx, dy) < .14) continue;
        line(pos, {x:pos.x + dx * 27, y:pos.y + dy * 27}, colors[i], 1.8);
        ctx.fillStyle = colors[i];
        ctx.fillText(letters[i], pos.x + dx * 38, pos.y + dy * 38);
    }
    circle(pos, 3.2, "#c8d6e5");
    ctx.restore();
}

function rod(a, b, r, palette, faded) {
    const dx = b.x - a.x, dy = b.y - a.y;
    const length = Math.max(.001, Math.hypot(dx, dy));
    const x = r * dy / length, y = -r * dx / length;
    const gradient = ctx.createLinearGradient(a.x - x, a.y - y, a.x + x, a.y + y);
    gradient.addColorStop(0, palette.dark);
    gradient.addColorStop(.38, palette.solid);
    gradient.addColorStop(.72, palette.solid);
    gradient.addColorStop(1, palette.dark);
    ctx.globalAlpha = faded ? .52 : 1;
    line(a, b, gradient, 2 * r);
    ctx.globalAlpha = 1;
}

function sphere(p, r, palette, kind, head) {
    const x = p.x - r * .27, y = p.y - r * .37;
    const g = ctx.createRadialGradient(x, y, r * .08, p.x, p.y, r);
    g.addColorStop(0, palette.light);
    g.addColorStop(.48, palette.solid);
    g.addColorStop(1, palette.dark);
    ctx.globalAlpha = kind < 0 ? .55 : 1;
    circle(p, r + 1, "#0b151ecc");
    circle(p, r, g);
    if (!head && kind <= 1) circle(p, r * .46, "#15212a");
    if (head && kind <= 1) circle(p, r * .83, "#ffffff66", true);
    ctx.globalAlpha = 1;
}

function skeleton(points, slot, project, parts, labels, counts) {
    const palette = palettes[slot];
    const xyz = points.map(p => p && p.slice(0, 3));
    const kind = points.map(p => p && p[3]);
    for (const p of points) {
        if (p) counts[p[3] < 0 ? 2 : p[3] > 1 ? 0 : 1]++;
    }
    // Дополнительные вершины только для рисования груди и позвоночника.
    for (const [i, j] of [[1, 2], [7, 8]]) {
        xyz.push(xyz[i] && xyz[j] && byIndex(xyz[i], xyz[j], .5));
        kind.push(Math.min(kind[i], kind[j]));
    }
    const bones = [[0, 13, .021], [1, 2, .026], [7, 8, .03], [13, 14, .034], [1, 3, .023], [2, 4, .023],
                   [3, 5, .018], [4, 6, .018], [7, 9, .031], [8, 10, .031], [9, 11, .024], [10, 12, .024]];
    for (const [i, j, radius] of bones) {
        if (!xyz[i] || !xyz[j]) continue;
        const predicted = Math.min(kind[i], kind[j]) < 0;
        // Короткие участки сортируются по глубине обеих фигур вместе, включая перекрещённые руки.
        const length = Math.hypot(...xyz[i].map((v, k) => xyz[j][k] - v));
        const count = clamp(Math.ceil(length / (predicted ? .045 : .095)), 1, 30);
        let a = project(xyz[i]);
        for (let k = 1; k <= count; k++) {
            const b = project(byIndex(xyz[i], xyz[j], k / count));
            const r = Math.max(1.25, radius * (a.k + b.k) / 2);
            if (!predicted || k % 2) {
                const start = a;
                parts.push({depth:(a.d + b.d) / 2, paint:() => rod(start, b, predicted ? r * .65 : r, palette, predicted)});
            }
            a = b;
        }
    }
    points.forEach((v, i) => {
        if (!v) return;
        const p = project(v), r = Math.max(2.5, p.k * (i === 0 ? .098 : (i >= 5 && i <= 6 ? .029 : .035)));
        parts.push({depth:p.d + .042, paint:() => sphere(p, r, palette, kind[i], i === 0)});
        if (i === 0) labels.push({x:p.x, y:p.y - r - 17, slot, palette});
    });
}

function drawScene() {
    if (!track || frameIndex < 0 || !width || !height) return;
    ctx.clearRect(0, 0, width, height);
    ctx.lineCap = "round";
    const project = projection(), frame = track.frames[frameIndex];
    const parts = [], labels = [], counts = [0, 0, 0];
    if (grid) drawGrid(project, frame[5] ?? -.95);
    for (let slot = 0; slot < 2; slot++) {
        if (frame[slot + 2]) skeleton(frame[slot + 2], slot, project, parts, labels, counts);
    }
    parts.sort((a, b) => a.depth - b.depth).forEach(p => p.paint());
    if (grid) {
        const o = project([0, 0, 0]);
        circle(o, 7, "#0b151eaa");
        circle(o, 6, frame[1] ? "#f2f6ff" : "#8a98ab", true);
        circle(o, 1.9, "#fff");
        axes(project);
    }
    if (labels.length === 2 && Math.hypot(labels[0].x - labels[1].x, labels[0].y - labels[1].y) < 28) {
        labels.sort((a,b) => a.x - b.x);
        labels[0].x -= 14;
        labels[1].x += 14;
    }
    ctx.textAlign = "center";
    ctx.textBaseline = "middle";
    ctx.font = "bold 12px system-ui";
    for (const tag of labels) {
        if (tag.y < 60) continue;
        circle(tag, 11, "#0b151edb");
        ctx.fillStyle = tag.palette.light;
        ctx.fillText("AB"[tag.slot], tag.x, tag.y);
    }
    $("noPose").hidden = parts.length > 0;
    label("center", frame[1] ? "Центр пары (0, 0, 0)" : "Центр пары не определён");
    ["tri","mono","pred"].forEach((id, i) => label(id, String(counts[i])));
}

function resize() {
    const dpr = Math.min(window.devicePixelRatio || 1, 2);
    width = canvas.clientWidth;
    height = canvas.clientHeight;
    canvas.width = Math.round(width * dpr);
    canvas.height = Math.round(height * dpr);
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    drawScene();
}
new ResizeObserver(resize).observe(canvas);

function setZoom(value) {
    zoom = clamp(value, .35, 4);
    label("scale", Math.round(100 * zoom) + "%");
    drawScene();
}
function preset(mode) {
    const view = [[-.48, .25], [0, 0], [Math.PI / 2, 0], [0, Math.PI / 2]][mode];
    az = clip.front + view[0];
    pitch = view[1];
    [...$("poses").children].forEach((b, i) => b.setAttribute("aria-pressed", String(i === mode)));
    setZoom(1);
}
const pointers = new Map();
const gap = () => {
    const [a, b] = pointers.values();
    return Math.max(1, Math.hypot(a.x - b.x, a.y - b.y));
};
canvas.onpointerdown = e => {
    canvas.setPointerCapture(e.pointerId);
    pointers.set(e.pointerId, {x:e.clientX, y:e.clientY});
};
canvas.onlostpointercapture = e => pointers.delete(e.pointerId);
canvas.onpointercancel = canvas.onpointerup = e => pointers.delete(e.pointerId);
canvas.onpointermove = e => {
    const old = pointers.get(e.pointerId);
    if (!old) return;
    const previous = pointers.size === 2 && gap();
    pointers.set(e.pointerId, {x:e.clientX, y:e.clientY});
    if (previous) {
        setZoom(zoom * gap() / previous);
    } else {
        az -= (e.clientX - old.x) * .009;
        pitch = clamp(pitch + (e.clientY - old.y) * .009, -90 * rad, 90 * rad);
        for (const b of $("poses").children) b.setAttribute("aria-pressed", "false");
        drawScene();
    }
};
canvas.onwheel = e => {
    e.preventDefault();
    setZoom(zoom * Math.exp(-clamp(e.deltaY * (e.deltaMode ? 30 : 1), -180, 180) * .0014));
};
canvas.ondblclick = $("reset").onclick = () => preset(0);
$("plus").onclick = () => setZoom(zoom * 1.18);
$("minus").onclick = () => setZoom(zoom / 1.18);
for (const b of $("poses").children) b.onclick = () => preset(Number(b.dataset.pose));
$("grid").onclick = () => {
    grid = !grid;
    toggle("grid", grid);
    drawScene();
};
$("full").hidden = !document.fullscreenEnabled;
$("full").onclick = async () => {
    if (document.fullscreenElement) await document.exitFullscreen();
    else await $("stage").requestFullscreen();
};

function formatTime(seconds, precise) {
    const whole = Math.floor(seconds * 100 + .001);
    const s = String(Math.floor(whole / 100) % 60).padStart(2, "0");
    return Math.floor(whole / 6000) + ":" + s + (precise ? "." + String(whole % 100).padStart(2, "0") : "");
}

function indexAt(seconds) {
    const frames = track.frames;
    let a = 0, b = frames.length;
    while (b - a > 1) {
        const mid = (a + b) >> 1;
        if (frames[mid][0] <= seconds + .001) a = mid;
        else b = mid;
    }
    return a;
}
function drawReference() {
    const overlay = $("overlay");
    if (!track || frameIndex < 0 || !video.videoWidth) return;
    const frame = track.frames[frameIndex];
    const heldOut = !(frame[4] & (1 << camera));
    let note = "Сплошные точки подтверждены несколькими ракурсами. Номера на видео меняют только исходный ракурс.";
    if (track.views === 1) {
        note = track.floor ? "Известное положение пола помогает оценить масштаб по щиколоткам. Глубина приблизительна."
            : "Глубина и расстояние между партнёрами приблизительны. Скрытый сустав исчезает после короткого прогноза.";
    }
    if (heldOut) {
        note = overlay.hidden ? "Этот ракурс не участвовал в расчёте. Включите проекцию для независимой проверки."
            : "Этот ракурс не участвовал в расчёте. Сравните проекцию скелетов с положением людей в кадре.";
    }
    label("note", note);
    if (overlay.hidden) return;
    overlay.width = video.videoWidth * 2;
    overlay.height = video.videoHeight * 2;
    const c = overlay.getContext("2d");
    c.scale(2, 2);
    c.lineCap = "round";
    for (let slot = 0; slot < 2; slot++) {
        const points = frame[slot + 2];
        if (!points) continue;
        const index = 4 + 2 * camera;
        const xy = points.map(p => p && p[index] != null && [p[index] * video.videoWidth / 10000, p[index + 1] * video.videoHeight / 10000]);
        const edges = [[0,1],[0,2],[1,2],[1,3],[2,4],[3,5],[4,6],[1,7],[2,8],[7,8],[7,9],[8,10],[9,11],[10,12]];
        for (const [i,j] of edges) {
            if (!xy[i] || !xy[j]) continue;
            c.beginPath();
            c.moveTo(...xy[i]);
            c.lineTo(...xy[j]);
            c.setLineDash(points[i][3] < 0 || points[j][3] < 0 ? [4,5] : []);
            c.lineWidth = 5;
            c.strokeStyle = "#071421aa";
            c.stroke();
            c.lineWidth = 2.5;
            c.strokeStyle = palettes[slot].solid;
            c.stroke();
        }
        c.setLineDash([]);
        for (const p of xy) {
            if (!p) continue;
            c.beginPath();
            c.arc(...p, 3, 0, Math.PI * 2);
            c.fillStyle = palettes[slot].light;
            c.fill();
        }
    }
}
function show(index) {
    if (frameIndex === index) return;
    frameIndex = index;
    const seek = $("seek");
    seek.value = index;
    seek.style.setProperty("--p", (100 * index / Math.max(1, track.frames.length - 1)) + "%");
    label("now", formatTime(track.frames[index][0], true));
    drawScene();
    drawReference();
}
function seekTo(index) {
    index = clamp(index, 0, track.frames.length - 1);
    show(index);
    if (video.readyState >= 1) video.currentTime = track.frames[index][0] - clip.offsets[camera] + .001;
}
function step(n) {
    video.pause();
    seekTo(frameIndex + n);
}
function play() {
    video.play().catch(e => {
        if (e.name !== "NotAllowedError" && e.name !== "AbortError") error("Не удалось воспроизвести видео. " + e.message);
    });
}
function playIcon() {
    $("play").querySelector("use").setAttribute("href", video.paused ? "#i-play" : "#i-pause");
    $("play").setAttribute("aria-label", video.paused ? "Воспроизвести" : "Пауза");
}
function sync(seconds) {
    if (!track || video.paused || video.seeking || video.readyState < 2) return;
    const t = seconds + clip.offsets[camera];
    if (t > track.end + .001) seekTo(0);
    else show(indexAt(t));
}
if ("requestVideoFrameCallback" in video) {
    function frame(_, info) {
        sync(info.mediaTime);
        video.requestVideoFrameCallback(frame);
    }
    video.requestVideoFrameCallback(frame);
} else {
    function tick() {
        sync(video.currentTime);
        if (!video.paused) requestAnimationFrame(tick);
    }
    video.addEventListener("play", tick);
}
video.onplay = video.onpause = playIcon;
video.onended = () => {
    seekTo(0);
    play();
};
video.onerror = () => error("Браузер не открыл видео WebM. " + (video.error?.message || ""));
$("seek").oninput = e => seekTo(Number(e.target.value));
$("play").onclick = () => video.paused ? play() : video.pause();
$("prev").onclick = () => step(-1);
$("next").onclick = () => step(1);
$("project").onclick = () => {
    $("overlay").hidden = !$("overlay").hidden;
    toggle("project", !$("overlay").hidden);
    drawReference();
};
$("speed").onchange = e => video.playbackRate = Number(e.target.value);
$("audio").onclick = () => {
    video.muted = !video.muted;
    $("audio").querySelector("use").setAttribute("href", video.muted ? "#i-mute" : "#i-sound");
};
$("marks").onchange = e => {
    if (e.target.value) seekTo(indexAt(Number(e.target.value)));
    e.target.selectedIndex = 0;
};

function buttons(id, names, current, action) {
    const group = $(id);
    group.hidden = names.length < 2;
    group.replaceChildren();
    names.forEach((text, i) => {
        const button = document.createElement("button");
        button.textContent = text;
        button.setAttribute("aria-pressed", String(current === i));
        button.onclick = () => action(i);
        group.appendChild(button);
    });
}
function useTrack(i, position) {
    const time = position ?? track.frames[frameIndex][0];
    track = clip.tracks[i];
    buttons("views", clip.tracks.map(t => t.floor ? "1 + пол" : t.views), i, j => useTrack(j));
    label("mode", clip.tracks.length > 1 ? "Камер в расчёте" : (track.views === 1 ? "Одна камера" : "Камер в расчёте — " + track.views));
    $("seek").max = track.frames.length - 1;
    label("end", formatTime(track.end, track.end < 10));
    frameIndex = -1;
    show(indexAt(time));
}
function makeURL(base64) {
    // Делим длинную запись на части, чтобы не создавать ещё одну большую строку с декодированным видео.
    const parts = [];
    for (let i = 0; i < base64.length; i += 262144) {
        const str = atob(base64.slice(i, i + 262144));
        const bytes = new Uint8Array(str.length);
        for (let j = 0; j < str.length; j++) bytes[j] = str.charCodeAt(j);
        parts.push(bytes);
    }
    return URL.createObjectURL(new Blob(parts, {type:"video/webm"}));
}
function useCamera(i, resume = !video.paused) {
    if (mediaURL) URL.revokeObjectURL(mediaURL);
    camera = i;
    buttons("camera", clip.videos.map((_, j) => String(j + 1)), i, j => useCamera(j));
    mediaURL = makeURL(clip.videos[i]);
    video.src = mediaURL;
    video.onloadedmetadata = () => {
        video.playbackRate = Number($("speed").value);
        seekTo(frameIndex);
        drawReference();
        if (resume) play();
    };
}
function useClip(i) {
    const resume = !clip || !video.paused;
    video.pause();
    clip = clips[i];
    buttons("clips", clips.map(c => c.title), i, j => { if (j !== i) useClip(j); });
    label("credit", clip.credit);
    $("speed").value = String(clip.speed);
    $("audio").hidden = !clip.audio;
    $("marks").hidden = !clip.marks.length;
    $("marks").replaceChildren(new Option("К моменту…", ""), ...clip.marks.map(([time, text]) => new Option(text, time)));
    useTrack(clip.tracks.length - 1, clip.start);
    preset(0);
    useCamera(0, resume);
}
document.addEventListener("keydown", e => {
    if (e.altKey || e.ctrlKey || e.metaKey || e.target.tagName === "SELECT") return;
    if (e.code === "Space") $("play").click();
    else if (e.key === "ArrowRight") step(1);
    else if (e.key === "ArrowLeft") step(-1);
    else if (["1","2","3"].includes(e.key)) preset(Number(e.key));
    else if (e.code === "KeyR") preset(0);
    else if (e.code === "KeyG") $("grid").click();
    else if (e.code === "KeyV") $("project").click();
    else if (e.code === "KeyF") $("full").click();
    else return;
    e.preventDefault();
});
useClip(0);
resize();
