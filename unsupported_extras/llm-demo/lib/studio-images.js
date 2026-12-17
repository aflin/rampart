/* Rampart Studio's images: job records, the engine (RIS Engine, ../../engine), and who may see
   what.  Used by apps/ris.js (the Images page's API) and by the chat's image tools
   (lib/studio-agent.js).

   A job is one request: a preview set, a full-size image, an upscale, an edit or an upload.  Its
   record is data/ris/jobs/<id>.json; its images are the engine's data/ris/images/img_NNNNN_.png.
   job.owner is the user who made it.  Jobs from before accounts have none: they belong to the
   first administrator (the earliest created).  Administrators may see and use every job. */

rampart.globalize(rampart.utils);
var curl = require("rampart-curl");

var ENGINE = "http://127.0.0.1:" + (process.env.RIS_ENGINE_PORT || 8189);

var dataDir = serverConf.dataRoot + "/ris";
var jobDir = dataDir + "/jobs";
var imageDir = dataDir + "/images";   // the engine's --out

/* made when first needed: in rampart's chat demo this module is loaded without the images part */
function makeDirs() {
    if (!stat(jobDir)) mkdir(jobDir);
}

var ASPECTS = {
    "1:1": [1, 1], "4:3": [4, 3], "3:4": [3, 4], "3:2": [3, 2],
    "2:3": [2, 3], "16:9": [16, 9], "9:16": [9, 16]
};
var SIZES = { "1": 1, "2": 2, "4": 4 };   // megapixels
var PREVIEW_MP = 0.0625;   // 256x256 at 1:1
var PREVIEW_COUNT = 4;

/* width and height near `mp` megapixels at the given aspect (or width/height ratio), multiples of 16 */
function dims(aspect, mp, ratio) {
    var a = ASPECTS[aspect] || ASPECTS["1:1"];
    var px = mp * 1024 * 1024;
    var w = Math.sqrt(px * (ratio || a[0] / a[1]));
    var h = px / w;
    var fit = Math.min(1, 4096 / Math.max(w, h));   // the engine's limits: 64-4096 px a side
    w = Math.max(64, w * fit);
    h = Math.max(64, h * fit);
    w = Math.round(w / 16) * 16;
    h = Math.round(h / 16) * 16;
    // rounding up can pass the engine's limit (4 MP at 3:2 would be 2512x1680)
    while (w * h > px) {
        if (w >= h) w -= 16;
        else h -= 16;
    }
    return [w, h];
}

/* a job's width/height ratio: uploads (and what is made from them) keep their own */
function jobRatio(job) {
    return job.ratio || (ASPECTS[job.aspect] ? ASPECTS[job.aspect][0] / ASPECTS[job.aspect][1] : job.width / job.height);
}

function uuid4() {
    return "xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx".replace(/[xy]/g, function (c) {
        var r = Math.random() * 16 | 0;
        return (c === "x" ? r : (r & 3 | 8)).toString(16);
    });
}

function randomSeed() {
    return Math.floor(Math.random() * 281474976710656);
}

/* ---- job records ---- */

function jobFile(id) {
    if (typeof id !== "string" || !/^[0-9a-f-]{36}$/.test(id)) return null;
    return jobDir + "/" + id + ".json";
}

function loadJob(id) {
    var f = jobFile(id);
    if (!f || !stat(f)) return null;
    try { return JSON.parse(readFile(f, true)); } catch (e) { return null; }
}

function saveJob(job) {
    makeDirs();
    writeFile(jobFile(job.id), JSON.stringify(job));
}

/* saveJob for a job that may have been canceled (its file deleted) meanwhile: not brought back */
function updateJob(job) {
    if (stat(jobFile(job.id))) saveJob(job);
}

function jobExists(job) {
    return !!stat(jobFile(job.id));
}

function removeJob(job) {
    var f = jobFile(job.id);
    if (f && stat(f)) rmFile(f);
}

/* records from before previews have a single `file` */
function jobFiles(job) {
    return job.files || (job.file ? [job.file] : []);
}

function isImageName(f) {
    return typeof f === "string" && /^img_\d+_\.png$/.test(f);
}

function removeImages(files) {
    files.forEach(function (f) {
        if (isImageName(f) && stat(imageDir + "/" + f)) rmFile(imageDir + "/" + f);
    });
}

/* every job record, newest first (done ones only, unless all) */
function allJobs(includeUnfinished) {
    var jobs = [];
    if (!stat(jobDir)) return jobs;
    readDir(jobDir).forEach(function (f) {
        if (!/\.json$/.test(f)) return;
        try {
            var j = JSON.parse(readFile(jobDir + "/" + f, true));
            if (!includeUnfinished && j.state !== "done") return;
            j.files = jobFiles(j);
            jobs.push(j);
        } catch (e) {}
    });
    jobs.sort(function (a, b) { return b.created - a.created; });
    return jobs;
}

/* ---- who owns what ---- */

/* the owner of jobs from before accounts: the first administrator, or null */
function legacyOwner() {
    var users = {};
    try { users = require(process.installPath + "/web_server/apps/auth.js").listUsers() || {}; } catch (e) {}
    var first = null;
    Object.keys(users).forEach(function (name) {
        var u = users[name];
        if (u.authLevel === 0 && (!first || (u.created || 0) < (first.created || 0))) first = u;
    });
    return first ? first.username || null : null;
}

/* legacy: legacyOwner(), when checking many jobs at once */
function ownerOf(job, legacy) {
    return job.owner || (legacy === undefined ? legacyOwner() : legacy);
}

/* user: req.userAuth ({username, authLevel}) */
function isAdmin(user) {
    return !!user && user.authLevel === 0;
}

function mayAccess(user, job, legacy) {
    return !!user && !!job && (isAdmin(user) || ownerOf(job, legacy) === user.username);
}

/* ---- the engine ---- */

/* why the engine did not answer: not running at all (no connection), or something else */
var ENGINE_DOWN = "The image engine is not running. On the server: ./studio.sh status (and engine/engine.log).";
function engineError(res, fallback) {
    return res.status ? fallback : ENGINE_DOWN;
}

/* the model a request names ("klein", "ming", ...), or null: the engine then uses the loaded one */
function modelName(v) {
    return typeof v === "string" && /^[a-z0-9_-]{1,32}$/.test(v) ? v : null;
}

/* the engine's models: {models: [{name, label, can_edit}], current, wanted, loading}, or {error} */
function engineInfo() {
    var res = curl.fetch(ENGINE + "/info", {maxTime: 10});
    if (res.status !== 200) return {error: engineError(res, "The image engine is not answering.")};
    try { return JSON.parse(res.text); } catch (e) { return {error: "The image engine sent no answer."}; }
}

/* the model a job without one will run on: the one being switched to, else the loaded one */
function activeModel() {
    var info = engineInfo();
    return info.error ? null : info.wanted || info.current || null;
}

/* send the job to the engine under the job's own id; returns an error string or undefined.
   Image i gets seed + i and captions[i] (one caption is used for every image).  A preview job
   renders PREVIEW_COUNT images, anything else one.  job.init: an image to start from, scaled to
   the job's size and noised to job.initT (upscales); job.ref: a reference image, resized to
   job.refMp megapixels first (edits). */
function submit(job, captions) {
    var n = job.kind === "preview" ? PREVIEW_COUNT : 1, images = [];
    for (var i = 0; i < n; i++)
        images.push({prompt: captions[Math.min(i, captions.length - 1)], seed: job.seed + i});
    var spec = {id: job.id, width: job.width, height: job.height, images: images};
    if (job.model) spec.model = job.model;
    if (job.init) {
        spec.init = job.init;
        spec.init_t = job.initT;
        if (job.via) {
            spec.via = job.via.map(function (wh) { return {width: wh[0], height: wh[1]}; });
            spec.via_t = job.viaT;
        }
    }
    if (job.ref) {
        spec.refs = [job.ref];
        spec.ref_mp = job.refMp;
    }
    if (job.box) {
        spec.box = job.box;
        spec.box_mp = job.boxMp;
        if (job.margin != null) spec.margin = job.margin;
        if (job.pin === false) spec.pin = false;
    }
    var res = curl.fetch(ENGINE + "/generate", {postJSON: spec, maxTime: 10});
    var body = {};
    try { body = JSON.parse(res.text); } catch (e) {}
    if (res.status !== 200 || !body.id)
        return res.status ? "The image engine rejected the job: " + (body.error || res.text) : ENGINE_DOWN;
}

function fail(job, msg) {
    job.state = "error";
    job.error = msg;
    job.finished = Date.now();
    updateJob(job);
}

/* the job brought up to date from the engine: the record (done, error), or for one in progress
   {id, state, ahead, loading}; {error} when the engine cannot be asked */
function refresh(job) {
    if (job.state === "done" || job.state === "error" || job.state === "enhancing") return job;
    var res = curl.fetch(ENGINE + "/status?id=" + job.id, {maxTime: 10});
    if (res.status === 404) {
        fail(job, "The image engine restarted and lost this job; please generate again.");
        return job;
    }
    if (res.status !== 200) return {error: engineError(res, "The image engine is not answering.")};
    var st = JSON.parse(res.text);
    if (st.model) job.model = st.model;   // a job without a model runs on the one loaded when it arrived
    if (st.state === "done") {
        job.state = "done";
        job.files = st.files;
        job.finished = Date.now();
        updateJob(job);
        return job;
    }
    if (st.state === "error" || st.state === "canceled") {
        fail(job, st.error || "Generation failed");
        return job;
    }
    return {id: job.id, state: st.state, ahead: st.position || 0, loading: st.loading || null};
}

/* stop a job that is not done, in the engine or before it gets there, deleting it and any images
   it already finished */
function cancelJob(job) {
    removeJob(job);
    // the engine may have the job even while it is marked enhancing (just submitted)
    curl.fetch(ENGINE + "/cancel", {postJSON: {id: job.id}, maxTime: 10});
    var res = curl.fetch(ENGINE + "/status?id=" + job.id, {maxTime: 10}), files = [];
    try { files = JSON.parse(res.text).files || []; } catch (e) {}
    removeImages(files);
}

/* ---- making images ---- */

/* an image (bytes of a PNG, JPEG, ...) added as an "upload" job of owner: the engine checks it,
   applies its EXIF rotation and scales it to at most 4 MP.  -> the job, or {error, status} */
function importImage(owner, bytes, filename, extra) {
    var name = "upload_" + uuid4(), path = imageDir + "/" + name;
    var fh = fopen(path, "w");
    fwrite(fh, bytes);
    fclose(fh);
    var res = curl.fetch(ENGINE + "/import", {postJSON: {name: name}, maxTime: 60});
    var r = {};
    try { r = JSON.parse(res.text); } catch (e) {}
    if (stat(path)) rmFile(path);
    if (res.status !== 200 || !r.file)
        return {status: res.status === 400 ? 400 : 502, error: r.error || engineError(res, "The image engine is not answering.")};
    var now = Date.now();
    var job = {id: uuid4(), kind: "upload", owner: owner, prompt: "", filename: String(filename || "").slice(0, 200),
               files: [r.file], width: r.width, height: r.height, size: r.width * r.height / 1048576,
               ratio: r.width / r.height, created: now, finished: now, state: "done"};
    for (var k in extra || {}) job[k] = extra[k];
    saveJob(job);
    return job;
}

/* a full-size image from a prompt as written (no prompt enhancement); opts: {owner, prompt,
   aspect, size (MP: 1, 2 or 4), seed, model, source}.  -> the job, or {error} */
function createImage(opts) {
    var aspect = ASPECTS[opts.aspect] ? opts.aspect : "1:1";
    var mp = SIZES[String(opts.size)] || 1;
    var wh = dims(aspect, mp);
    var seed = parseInt(opts.seed, 10);
    if (isNaN(seed) || seed < 0) seed = randomSeed();
    var job = {id: uuid4(), kind: "full", owner: opts.owner, prompt: String(opts.prompt || "").trim(),
               aspect: aspect, size: mp, width: wh[0], height: wh[1], seed: seed, upsample: false,
               model: modelName(opts.model), created: Date.now(), state: "queued"};
    if (opts.source) job.source = opts.source;
    if (!job.prompt) return {error: "no prompt"};
    var err = submit(job, [job.prompt]);
    if (err) return {error: err};
    saveJob(job);
    return job;
}

/* image `index` of job `parent` changed as the prompt says; opts: {owner, parent, index, prompt,
   size (MP), seed, model, box, margin, pin, source}.  -> the job, or {error} */
function createEdit(opts) {
    var parent = opts.parent, files = jobFiles(parent);
    var src = files[parseInt(opts.index, 10) || 0];
    if (!src) return {error: "Unknown image"};
    var prompt = String(opts.prompt || "").trim();
    if (!prompt) return {error: "Describe the change first."};
    var mp = SIZES[String(opts.size)] || 1;
    var ratio = jobRatio(parent);
    var wh = dims(parent.aspect, mp, ratio);
    var seed = parseInt(opts.seed, 10);
    if (isNaN(seed) || seed < 0) seed = randomSeed();
    // the image as reference, at its own size up to 1 MP (previews at 0.25 MP, which kept their framing best)
    var job = {id: uuid4(), kind: "edit", owner: opts.owner, parent: parent.id, ref: src,
               refMp: Math.min(1, Math.max(0.25, parent.size || 1)),
               prompt: prompt, aspect: parent.aspect, ratio: parent.ratio, size: mp, width: wh[0], height: wh[1],
               seed: seed, model: modelName(opts.model), created: Date.now(), state: "queued"};
    if (opts.source) job.source = opts.source;
    // a box: only that part of the image changes, and the result keeps the image's own size
    var box = Array.isArray(opts.box) && opts.box.length === 4 ? opts.box.map(Number) : null;
    if (box && box.every(isFinite)) {
        job.box = box;
        job.boxMp = mp;
        job.size = parent.size;
        job.width = parent.width;
        job.height = parent.height;
        if (opts.margin != null && isFinite(opts.margin)) job.margin = Number(opts.margin);
        if (opts.pin === false) job.pin = false;
    }
    var err = submit(job, [prompt]);
    if (err) return {error: err};
    saveJob(job);
    return job;
}

/* the URL an image is served at to those who may see it */
function imageUrl(job, f) {
    return "/apps/ris/image.png?f=" + encodeURIComponent(f) + "&j=" + encodeURIComponent(job.id);
}

/* is the images part installed here (the chat runs without it in rampart's demo)? */
function available() {
    return !!stat(process.scriptPath + "/apps/ris.js");
}

module.exports = {
    ENGINE: ENGINE, ASPECTS: ASPECTS, SIZES: SIZES, PREVIEW_MP: PREVIEW_MP, PREVIEW_COUNT: PREVIEW_COUNT,
    imageDir: imageDir, dims: dims, jobRatio: jobRatio, uuid4: uuid4, randomSeed: randomSeed,
    jobFile: jobFile, loadJob: loadJob, saveJob: saveJob, updateJob: updateJob, jobExists: jobExists,
    removeJob: removeJob, jobFiles: jobFiles, isImageName: isImageName, removeImages: removeImages,
    allJobs: allJobs, legacyOwner: legacyOwner, ownerOf: ownerOf, isAdmin: isAdmin, mayAccess: mayAccess,
    engineError: engineError, ENGINE_DOWN: ENGINE_DOWN, modelName: modelName, engineInfo: engineInfo,
    activeModel: activeModel, submit: submit, fail: fail, refresh: refresh, cancelJob: cancelJob,
    importImage: importImage, createImage: createImage, createEdit: createEdit, imageUrl: imageUrl,
    available: available
};
