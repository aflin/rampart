/* The chat's image tools, offered when Rampart Studio's images are installed here
   (studio-images.js available()):

     create_image  a new image from a prompt the chat model writes
     edit_image    the most recent image in the conversation (one the user attached, or one these
                   tools made) changed as an instruction says

   They run on the image engine with whichever model is loaded (FLUX 3 Image Klein or Ming-Image),
   as jobs of the signed-in user, so the results are also in their Images gallery.  A result goes
   back to the page as `gallery' entries ({job, file, url, width, height}) that it shows, not as
   images for the model: the model wrote the prompt, and a model server could not fetch the URL.
*/

rampart.globalize(rampart.utils);

var lib = process.scriptPath + "/lib/";
var images = require(lib + "studio-images.js");

var POLL_MS = 1000;
var WAIT_MAX_MS = 20 * 60 * 1000;   /* a large edit on a slow machine; then the tool gives up */
var ASPECTS = ["1:1", "4:3", "3:4", "3:2", "2:3", "16:9", "9:16"];

var DEFS = [
    { type: "function", function: {
        name: "create_image",
        description: "Create an image with Rampart Studio's image model and show it to the user (it is also " +
            "saved in their Images gallery). Write the prompt as a detailed description of the picture: the " +
            "subject, setting, composition, style, lighting and colours. Put any text that should appear in " +
            "the image in quotes, exactly as it should read. Takes from a few seconds to a few minutes.",
        parameters: { type: "object", properties: {
            prompt: { type: "string", description: "A detailed description of the image." },
            aspect: { type: "string", enum: ASPECTS, description: "Width:height. Default 1:1." },
            size: { type: "string", enum: ["1", "2", "4"], description: "Megapixels. Default 1; larger is slower." }
        }, required: ["prompt"] }
    } },
    { type: "function", function: {
        name: "edit_image",
        description: "Change the most recent image in this conversation (one the user attached, or the last " +
            "one made with create_image or edit_image) as the instruction says, keeping everything else, and " +
            "show the result to the user (it is also saved in their Images gallery). Write the instruction as " +
            "a short command, e.g. 'make the sky stormy' or 'change the sign to read \"OPEN\"'.",
        parameters: { type: "object", properties: {
            instruction: { type: "string", description: "What to change." },
            size: { type: "string", enum: ["1", "2", "4"], description: "Megapixels. Default: about the image's own size." }
        }, required: ["instruction"] }
    } }
];

function definitions() {
    return DEFS;
}

function describe(name, args) {
    var s = String(name == "create_image" ? args.prompt || "" : args.instruction || "");
    if (s.length > 80) s = s.slice(0, 77) + "...";
    return (name == "create_image" ? "Creating an image" : "Editing the image") + (s ? ": " + s : "");
}

/* the most recent image of the conversation: {job, file} made by these tools (in this turn, or
   kept in a tool part of an earlier message), or {data, name} attached by the user; null if none */
function latestImage(turn) {
    if (turn.made && turn.made.length) return turn.made[turn.made.length - 1];
    var msgs = turn.conv || [];
    for (var i = msgs.length - 1; i >= 0; i--) {
        var m = msgs[i], j;
        if (m.role == "assistant") {
            var parts = m.parts || [];
            for (j = parts.length - 1; j >= 0; j--) {
                var g = parts[j].type == "tool" && parts[j].gallery;
                if (g && g.length && g[g.length - 1].job) return g[g.length - 1];
            }
        } else if (m.role == "user") {
            var att = m.attachments || [];
            for (j = att.length - 1; j >= 0; j--)
                if (att[j].kind == "image" && /^data:image\//.test(att[j].data || ""))
                    return { data: att[j].data, name: att[j].name };
        }
    }
    return null;
}

/* the size (MP) nearest the image's own */
function nearestSize(mp) {
    var best = "1";
    ["1", "2", "4"].forEach(function (s) {
        if (Math.abs(Math.log(+s / (mp || 1))) < Math.abs(Math.log(+best / (mp || 1)))) best = s;
    });
    return best;
}

/* the job and image index to edit, or {error} */
function editSource(turn) {
    var src = latestImage(turn), user = turn.user;
    if (!src) return { error: "There is no image in this conversation to edit. Ask the user to attach one, " +
                               "or create one with create_image." };
    if (src.job) {
        var parent = images.loadJob(src.job);
        if (!parent || !images.mayAccess(user, parent)) return { error: "That image is no longer available." };
        var index = images.jobFiles(parent).indexOf(src.file);
        return index < 0 ? { error: "That image is no longer available." } : { parent: parent, index: index };
    }
    var m = /^data:image\/[A-Za-z0-9.+-]+;base64,([\s\S]*)$/.exec(src.data);
    if (!m) return { error: "The attached image could not be read." };
    var job = images.importImage(user.username, sprintf("%!B", m[1]), src.name || "attached image",
                                 { source: "chat" });
    return job.error ? { error: job.error } : { parent: job, index: 0 };
}

/* run one call: done({content, summary, status, gallery}); alive() is false once the turn was
   stopped, and the job is then canceled */
function run(turn, name, args, alive, done) {
    function fail(msg) {
        done({ content: "Error: " + msg, summary: "Error: " + msg, status: "error" });
    }
    var user = turn.user;
    if (!user) return fail("no signed-in user");
    var job;
    if (name == "create_image") {
        job = images.createImage({ owner: user.username, prompt: args.prompt, aspect: args.aspect,
                                   size: args.size, source: "chat" });
    } else {
        var src = editSource(turn);
        if (src.error) return fail(src.error);
        job = images.createEdit({ owner: user.username, parent: src.parent, index: src.index,
                                  prompt: args.instruction, size: args.size || nearestSize(src.parent.size),
                                  source: "chat" });
    }
    if (job.error) return fail(job.error);

    var started = Date.now(), misses = 0;
    function check() {
        if (!alive()) return images.cancelJob(job);
        var r = images.refresh(job);
        if (r.error) {   /* the engine did not answer: a few tries, then give up */
            if (++misses > 10) return fail(r.error);
        } else misses = 0;
        if (job.state == "error") return fail(job.error || "the image could not be made");
        if (job.state != "done") {
            if (Date.now() - started > WAIT_MAX_MS) {
                images.cancelJob(job);
                return fail("the image took too long and was canceled");
            }
            return setTimeout(check, POLL_MS);
        }
        var gallery = images.jobFiles(job).map(function (f) {
            return { job: job.id, file: f, url: images.imageUrl(job, f), width: job.width, height: job.height };
        });
        (turn.made = turn.made || []).push(gallery[gallery.length - 1]);
        var what = name == "create_image" ? "The image" : "The edited image";
        var text = what + " (" + job.width + "x" + job.height + ", made with " + (job.model || "the image model") +
                   ") is shown to the user and saved in their Images gallery. Do not describe it as if you could " +
                   "see it unless you can; ask the user if it needs changes.";
        done({ content: text, summary: what + " is ready (" + job.width + "x" + job.height + ").",
               status: "ok", gallery: gallery });
    }
    setTimeout(check, POLL_MS);
}

module.exports = { definitions: definitions, describe: describe, run: run, available: images.available };
