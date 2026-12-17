/* Rampart Studio: one model download, run as its own process by studio-modelstore.js
   (rampart studio-model-download.js <job file>), so it outlives the request that started it.

   The job file ({source, name, quant, mmproj, draft: {kind, quant}, manifest}) is updated as it
   goes: state queued -> running -> done | error, the file being fetched and its progress, and
   when done the files it fetched; the model is then recorded in the manifest (data/llm/models.json)
   with its projector and draft.  rampart-models.js keeps a .part file, so a download stopped
   part way resumes when started again. */

rampart.globalize(rampart.utils);
var models = require("rampart-models");

var jobFile = process.argv[2];
var job = JSON.parse(readFile(jobFile, true));

function save() {
    writeFile(jobFile + ".tmp", JSON.stringify(job));
    rename(jobFile + ".tmp", jobFile);
}

var last = 0;
function progress(i) {
    job.file = String(i.file || "").split("/").pop();
    job.got = i.got;
    job.total = i.total;
    job.mbps = i.mbps;
    var now = Date.now();
    if (now - last > 1000) { last = now; save(); }
}

function quantOf(file) {
    var m = /(?:^|[-_.])((?:ud-)?(?:i?q[0-9][a-z0-9_]*|mxfp[0-9][a-z0-9_]*|f16|f32|bf16|fp16|fp32))(?:-\d{5}-of-\d{5})?\.gguf$/i
            .exec(String(file).split("/").pop());
    return m ? m[1].toUpperCase() : null;
}

try {
    job.state = "running";
    job.started = Date.now();
    save();
    var src = job.source, o = { category: "gen", progress: progress };
    var files = {};
    job.step = "model";
    if (/^https?:\/\//i.test(src)) {
        files.model = models.url(src, o);
    } else {
        var mo = Object.assign({}, o, { format: "gguf" });
        if (job.quant) mo.quant = job.quant;
        files.model = models.get(src, mo);
    }
    if (job.mmproj && !/^https?:/i.test(src)) {
        job.step = "projector";
        files.mmproj = models.mmprojGet(src, Object.assign({}, o, { quant: job.mmproj === true ? undefined : job.mmproj }));
    }
    if (job.draft && !/^https?:/i.test(src)) {
        job.step = "draft";
        var dopts = Object.assign({}, o, { kind: job.draft.kind });
        if (job.draft.quant) dopts.quant = job.draft.quant;
        files.draft = { file: models.draftGet(src, dopts), kind: job.draft.kind };
    }
    job.files = files;
    job.state = "done";
    /* the manifest: this model, with its projector and draft */
    var man = {};
    try { man = JSON.parse(readFile(job.manifest, true)); } catch (e) {}
    man[files.model] = { name: job.name, repo: /\//.test(src) && !/^https?:/i.test(src) ? src : null,
                         catalog: /\//.test(src) ? null : src, quant: job.quant || quantOf(files.model),
                         mmproj: files.mmproj || null, draft: files.draft || null, downloaded: Date.now() };
    writeFile(job.manifest + ".tmp", JSON.stringify(man, null, 2));
    rename(job.manifest + ".tmp", job.manifest);
} catch (e) {
    job.state = "error";
    job.error = String(e && e.message || e);
}
job.finished = Date.now();
save();
