/* The models: those in studio-models.js, those an administrator adds in the
   page (shared), and a user's own.  Added models are OpenAI-compatible
   servers given by URL.

   A user's own model is `restricted': its address must be public, and is
   checked and pinned for every request.  Nothing typed into the page is
   expanded from environment variables, and nothing is requested of a server
   except through request() and query() here. */

rampart.globalize(rampart.utils);

var llm = require("rampart-llm.js");
var curl = require("rampart-curl");
var lib = process.scriptPath + "/lib/";

var EFFORTS = { openai: ["low", "medium", "high"], llama: ["low", "medium", "xhigh"] };

/* studio-models.js's models, and the one Rampart Studio runs with rampart's llama-server (as
   "studio", while it is set to run: lib/studio-llamaserver.js) */
function fileModels() {
    var f = require(lib + "studio-models.js"), out = {};
    for (var k in f.models || {}) out[k] = f.models[k];
    var e = require(lib + "studio-llamaserver.js").chatEntry(f.chatPrompt);
    if (e) out.studio = e;
    out.defaultModel = f.defaultModel || null;
    return out;
}

function chatPrompt() {
    return require(lib + "studio-models.js").chatPrompt;
}

function str(v, max) {
    return String(v === undefined || v === null ? "" : v).slice(0, max || 2000);
}

/* a header name or value: one line */
function line(v, max) {
    return str(v, max).replace(/[\r\n\0]+/g, " ");
}

/* the API root from what was typed: "http://host:8080" means its /v1 */
function apiUrl(url) {
    url = str(url).trim().replace(/[?#].*$/, "").replace(/\/+$/, "")
                  .replace(/\/(chat\/completions|completions|models)$/, "");
    if (/^https?:\/\/[^\/]+$/i.test(url)) url += "/v1";
    return url;
}

/* a definition from the page, made safe to keep: {error} or {model} */
function clean(n, restricted) {
    n = n || {};
    var m = {
        label: str(n.label, 80).trim(), url: apiUrl(n.url), apiKey: line(n.apiKey, 4000).trim(),
        headers: {}, model: str(n.model, 200).trim(),
        vision: /^(yes|no)$/.test(n.vision) ? n.vision : "auto",
        reasoning: EFFORTS[n.reasoning] ? n.reasoning : "none",
        system: str(n.system, 20000)
    };
    if (!m.label) return { error: "The model needs a name." };
    if (!/^https?:\/\/[^\/]/i.test(m.url)) return { error: "Enter an http or https URL." };
    var count = 0;
    for (var k in n.headers || {})
        if (/^[A-Za-z0-9_\-]{1,100}$/.test(k) && count++ < 30) m.headers[k] = line(n.headers[k], 4000);
    if (restricted) {
        var v = require(lib + "studio-webtools.js").vetUrl(m.url);
        if (v.error) return { error: v.error + ". Your own models must be at public addresses." };
    }
    return { model: m };
}

/* an added definition as the rest of the program sees a model */
function entry(def, restricted) {
    return {
        label: def.label, engine: "openai", ui: true, restricted: restricted,
        baseURL: def.url, apiKey: def.apiKey, headers: def.headers, model: def.model,
        vision: def.vision == "auto" ? undefined : def.vision == "yes",
        sysPrompt: def.system || chatPrompt(),
        params: {},
        thinking: def.reasoning == "llama",
        efforts: EFFORTS[def.reasoning] || [],
        effortStyle: def.reasoning
    };
}

/* curl options that keep a restricted model at the public address it names;
   throws if it is not (or is no longer) public */
function pin(e) {
    if (!e.restricted) return null;
    var v = require(lib + "studio-webtools.js").vetUrl(e.baseURL);
    if (v.error) throw new Error(e.label + ": " + v.error);
    return v.opts;
}

/* the server's address without the API path */
function root(e) {
    if (e.engine == "openai") return e.baseURL.replace(/\/v1\/?$/, "");
    return "http://" + (e.server || "127.0.0.1") + ":" +
           (e.port || (e.engine == "ollama" ? 11434 : 8080));
}

/* GET url as this model: {data} or {error} */
function request(e, url) {
    var opts = { "max-time": 8, "connect-timeout": 4, headers: [] };
    for (var k in e.headers || {}) opts.headers.push(k + ": " + e.headers[k]);
    if (e.apiKey) opts.headers.push("Authorization: Bearer " + e.apiKey);
    try {
        var pinned = pin(e);
        for (var o in pinned || {}) opts[o] = pinned[o];
        var r = curl.fetch(url, opts);
        if (!r.status) return { error: r.errMsg || "could not connect" };
        if (r.status != 200) return { error: "HTTP " + r.status };
        return { data: JSON.parse(bufferToString(r.body)) };
    } catch (err) { return { error: err.message }; }
}

/* name, image support and context size, as far as the server tells */
function probe(e) {
    var info = { name: e.model || "", vision: false, maxTokens: 0, online: false, names: [] };
    /* the model Rampart Studio runs: say so while it starts (or if it did not) */
    if (e.studio) {
        var st = require(lib + "studio-llamaserver.js").status();
        if (st.state === "loading") { info.loading = true; info.name = e.label; return info; }
        if (st.state === "failed") { info.error = "it did not start: see the Models page"; return info; }
    }
    var got = request(e, e.engine == "openai" ? e.baseURL + "/models" : root(e) + "/v1/models");
    var list = got.data && (got.data.data || got.data.models);
    if (list && list.length) {
        var m = list[0];
        for (var i = 0; i < list.length; i++) {
            if (list[i].id == e.model) m = list[i];
            if (info.names.length < 500) info.names.push(str(list[i].id, 200));
        }
        info.online = true;
        if (!info.name) info.name = str(m.id, 200);
        var mods = (m.architecture && m.architecture.input_modalities) || [];
        if (mods.indexOf("image") >= 0) info.vision = true;
        info.maxTokens = +(m.context_length || (m.meta && m.meta.n_ctx) || m.max_model_len) || 0;
    } else
        info.error = got.error || "the server listed no models";
    if (e.engine == "llamaCpp" || (e.ui && info.online)) {
        var props = request(e, root(e) + "/props").data;     /* llama-server */
        if (props && props.default_generation_settings) {
            if (props.modalities && props.modalities.vision) info.vision = true;
            if (props.default_generation_settings.n_ctx) info.maxTokens = props.default_generation_settings.n_ctx;
        }
    }
    /* a server without a model list still works if the model is named */
    if (!info.online && e.ui && e.model) info.unlisted = true;
    if (e.vision !== undefined) info.vision = !!e.vision;
    return info;
}

function makeClient(e) {
    var c;
    if (e.ui) {
        /* the address and secrets go on afterwards: the constructor would
           expand ${VARIABLES} in them */
        c = new llm.openaiCompat({ baseURL: "http://unset.invalid/v1", noProbe: true });
        c.apiBase = c.urlbase = e.baseURL;
        c.apiKey = e.apiKey || undefined;
        c.headers = e.headers;
        return c;
    }
    /* the key goes on afterwards, as above: the constructor would expand ${VARIABLES} in it */
    if (e.engine == "openai")
        c = new llm.openaiCompat({ baseURL: e.baseURL });
    else if (e.engine == "ollama")
        c = new llm.ollama({ server: e.server || "127.0.0.1", port: e.port || 11434 });
    else {
        /* llama-server, as llm.llamaCpp sets it up, but without its check of GET / at creation,
           which rampart's own llama-server (rampart-langtools: no web UI there, so 404) fails,
           and which makes a stopped server throw here instead of answering with an error */
        c = new llm.openaiCompat({ baseURL: "http://" + (e.server || "127.0.0.1") + ":" + (e.port || 8080) + "/v1" });
        c._type = "llamaCpp";
        c.model = "mymod";
    }
    if (e.apiKey) c.apiKey = e.apiKey;
    return c;
}

/* A client holds one request's state, its stop flag among it, and a new
   request clears that flag.  Each request gets its own copy, pinned afresh,
   so a stopped request stays stopped when the next one follows at once. */
function turnClient(e, client) {
    var copy = {};
    for (var k in client) copy[k] = client[k];
    copy.curlOptions = pin(e);
    return copy;
}

module.exports = { fileModels: fileModels, clean: clean, entry: entry, apiUrl: apiUrl,
                   probe: probe, makeClient: makeClient, turnClient: turnClient };
