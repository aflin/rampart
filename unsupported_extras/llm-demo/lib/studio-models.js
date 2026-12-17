/* The LLM backends the chat can use.  Edit this file to point at your own.

   Fields per entry:
     label      – name shown in the model picker
     engine     – "llamaCpp", "ollama" or "openai" (any OpenAI-compatible server)
     server     – host of the LLM server (llamaCpp / ollama; default 127.0.0.1)
     port       – its port (default 8080 for llamaCpp, 11434 for ollama)
     baseURL    – for "openai": e.g. "http://host:8000/v1"
     apiKey     – for "openai": optional
     model      – model name sent in requests ("" = ask the server)
     sysPrompt  – system message for every conversation (users can add to it)
     params     – default sampling parameters
     vision     – true/false to override detection of image support
     efforts    – reasoning-effort levels the chat template accepts, if any
     thinking   – true if thinking can be switched on and off
     maxRounds  – most tool-calling rounds per question (default 12)

   Tool calling needs a server and chat template that support OpenAI-style
   tools (llama-server --jinja, vLLM, ollama).
*/

var chatPrompt = "You are a helpful assistant. Be clear and well organized. " +
    "Use markdown, with fenced code blocks naming their language, and write " +
    "formulas in LaTeX ($...$ inline, $$...$$ on their own lines). " +
    "When you have tools, use them for facts you are not sure of or that may " +
    "have changed, and cite the pages you relied on with their URLs.";

/* rampart's chat demo (unsupported_extras/llm-demo; Rampart Studio's own version has no fixed
   models): the "Local model", an LLM server at RIS_CHAT_URL, default http://127.0.0.1:8080.
   A bare address is taken as llama-server (thinking and effort controls); one with a path, such
   as http://host:8000/v1, as any OpenAI-compatible server.  More can be added in the page
   (+ Add model). */
function localModel() {
    var url = process.env.RIS_CHAT_URL || "http://127.0.0.1:8080";
    var m = /^(https?):\/\/(\[[^\]]+\]|[^\/:]+)(?::(\d+))?(\/.*)?$/.exec(url) || [];
    var entry = { label: "Local model", model: "", sysPrompt: chatPrompt,
                  params: { temperature: 0.6, max_tokens: 32768 } };
    if (m[4] && m[4] != "/") {
        entry.engine = "openai";
        entry.baseURL = url.replace(/\/+$/, "");
    } else {
        entry.engine = "llamaCpp";
        entry.server = m[2] || "127.0.0.1";
        entry.port = parseInt(m[3], 10) || (m[1] == "https" ? 443 : 8080);
        entry.efforts = ["low", "medium", "xhigh"];
        entry.thinking = true;
    }
    if (process.env.RIS_CHAT_KEY) entry.apiKey = process.env.RIS_CHAT_KEY;
    return entry;
}

module.exports = {
    models: { local: localModel() },
    defaultModel: "local",
    chatPrompt: chatPrompt
};
