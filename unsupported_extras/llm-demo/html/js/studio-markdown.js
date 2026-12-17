/* Markdown with math, code highlighting, tables, footnotes, task lists and
   diagrams, for text that is still streaming in.

   StudioMarkdown.render(element, text, final) updates `element' in place,
   touching only the top-level blocks that changed.  Raw HTML in the text is
   shown as text, and everything is sanitised: the text comes from a model
   that may be repeating what some web page told it to.

   Uses (from CDNs, see index.html): markdown-it, markdown-it-footnote,
   DOMPurify, KaTeX, Prism; Mermaid is loaded when first needed. */

var StudioMarkdown = (function () {
    'use strict';

    var MERMAID = 'https://cdn.jsdelivr.net/npm/mermaid@11.4.1/dist/mermaid.min.js';
    var md = null;

    function esc(s) {
        return String(s).replace(/&/g, '&amp;').replace(/</g, '&lt;')
                        .replace(/>/g, '&gt;').replace(/"/g, '&quot;');
    }

    function tex(src, display) {
        if (!window.katex) return esc((display ? '$$' : '$') + src + (display ? '$$' : '$'));
        try {
            return katex.renderToString(src, { displayMode: display, throwOnError: false,
                                               strict: 'ignore', trust: false });
        } catch (e) {
            return '<code class="math-error">' + esc(src) + '</code>';
        }
    }

    /* ---- math: $x$, $$x$$, \(x\), \[x\] ---- */

    function escaped(s, i) {
        var n = 0;
        while (i - 1 - n >= 0 && s[i - 1 - n] === '\\') n++;
        return n % 2 === 1;
    }

    function findClose(s, from, close) {
        var i = s.indexOf(close, from);
        while (i >= 0 && close[0] === '$' && escaped(s, i)) i = s.indexOf(close, i + 1);
        return i;
    }

    function mathInline(state, silent) {
        var s = state.src, p = state.pos, open, close, display = false;
        if (s.startsWith('$$', p)) { open = close = '$$'; display = true; }
        else if (s[p] === '$') { open = close = '$'; }
        else if (s.startsWith('\\(', p)) { open = '\\('; close = '\\)'; }
        else if (s.startsWith('\\[', p)) { open = '\\['; close = '\\]'; display = true; }
        else return false;

        var start = p + open.length;
        var end = findClose(s, start, close);
        /* a single $ is money unless it hugs its content and is not
           followed by a digit: "$5 and $10" stays text */
        if (open === '$') {
            if (/\s|\$/.test(s[start] || ' ')) return false;
            while (end >= 0 && (/\s/.test(s[end - 1]) || /\d/.test(s[end + 1] || '')))
                end = findClose(s, end + 1, close);
        }
        if (end < 0 || end === start || end >= state.posMax) return false;
        var body = s.slice(start, end);
        if (/\n\s*\n/.test(body)) return false;
        if (!silent) {
            var t = state.push('math_inline', 'math', 0);
            t.content = body;
            t.meta = { display: display };
        }
        state.pos = end + close.length;
        return true;
    }

    /* a display formula on lines of its own, possibly several */
    function mathBlock(state, startLine, endLine, silent) {
        var pos = state.bMarks[startLine] + state.tShift[startLine];
        var max = state.eMarks[startLine];
        if (state.sCount[startLine] - state.blkIndent >= 4) return false;
        var head = state.src.slice(pos, pos + 2);
        var close = head === '$$' ? '$$' : head === '\\[' ? '\\]' : null;
        if (!close) return false;

        var lines = [], line = startLine, first = state.src.slice(pos + 2, max), found = false;
        var at = first.indexOf(close);
        if (at >= 0) {
            if (first.slice(at + 2).trim() !== '') return false;    /* text follows: inline */
            lines.push(first.slice(0, at));
            found = true;
        } else {
            lines.push(first);
            for (line = startLine + 1; line < endLine; line++) {
                if (state.sCount[line] < state.blkIndent) break;
                var l = state.src.slice(state.bMarks[line] + state.tShift[line], state.eMarks[line]);
                var c = l.indexOf(close);
                if (c >= 0) {
                    lines.push(l.slice(0, c));
                    found = true;
                    break;
                }
                lines.push(l);
            }
        }
        if (!found) return false;
        if (silent) return true;
        var t = state.push('math_block', 'math', 0);
        t.block = true;
        t.content = lines.join('\n').trim();
        t.map = [startLine, line + 1];
        state.line = line + 1;
        return true;
    }

    /* "- [ ] item" and "- [x] item" */
    function taskLists(state) {
        var t = state.tokens;
        for (var i = 2; i < t.length; i++) {
            if (t[i].type !== 'inline' || t[i - 1].type !== 'paragraph_open' ||
                t[i - 2].type !== 'list_item_open') continue;
            var first = t[i].children[0];
            var m = first && first.type === 'text' && first.content.match(/^\[([ xX])\]\s+/);
            if (!m) continue;
            first.content = first.content.slice(m[0].length);
            var box = new state.Token('html_inline', '', 0);
            box.content = '<input type="checkbox" disabled' + (m[1] === ' ' ? '' : ' checked') + '> ';
            t[i].children.unshift(box);
            t[i - 2].attrJoin('class', 'task');
        }
    }

    function setup() {
        if (md || !window.markdownit) return md;
        md = window.markdownit({ html: false, linkify: true, breaks: true, typographer: false });
        md.linkify.set({ fuzzyLink: false, fuzzyEmail: false });
        if (window.markdownitFootnote) md.use(window.markdownitFootnote);
        md.inline.ruler.before('escape', 'math_inline', mathInline);
        md.block.ruler.before('fence', 'math_block', mathBlock,
                              { alt: ['paragraph', 'reference', 'blockquote', 'list'] });
        md.core.ruler.after('inline', 'task_lists', taskLists);
        md.renderer.rules.math_inline = function (tokens, i) {
            return tex(tokens[i].content, tokens[i].meta.display);
        };
        md.renderer.rules.math_block = function (tokens, i) {
            return '<div class="math-block">' + tex(tokens[i].content, true) + '</div>';
        };
        md.renderer.rules.fence = md.renderer.rules.code_block = function (tokens, i) {
            var lang = String(tokens[i].info || '').trim().split(/\s+/)[0];
            if (/^(latex|tex|math)$/i.test(lang) && /^\s*(\$\$|\\\[)/.test(tokens[i].content) === false &&
                lang.toLowerCase() === 'math')
                return '<div class="math-block">' + tex(tokens[i].content, true) + '</div>';
            return '<div class="code-block" data-lang="' + esc(lang) + '"><div class="code-head"><span>' +
                   esc(lang || 'text') + '</span><button type="button" class="copy-code">Copy</button></div>' +
                   '<pre><code class="language-' + esc(lang || 'none') + '">' +
                   esc(tokens[i].content.replace(/\n$/, '')) + '</code></pre></div>';
        };
        md.renderer.rules.table_open = function () { return '<div class="table-wrap"><table>'; };
        md.renderer.rules.table_close = function () { return '</table></div>'; };

        DOMPurify.addHook('afterSanitizeAttributes', function (node) {
            if (node.tagName === 'A' && node.getAttribute('href') &&
                node.getAttribute('href')[0] !== '#') {
                node.setAttribute('target', '_blank');
                node.setAttribute('rel', 'noopener noreferrer nofollow');
            }
            /* a remote image is a request the model chooses, which can carry
               data out; show a link to click instead */
            if (node.tagName === 'IMG' && !/^data:image\//.test(node.getAttribute('src') || '')) {
                var a = document.createElement('a');
                var src = node.getAttribute('src') || '';
                if (/^https?:\/\//i.test(src)) {
                    a.href = src;
                    a.target = '_blank';
                    a.rel = 'noopener noreferrer nofollow';
                }
                a.textContent = '[image: ' + (node.getAttribute('alt') || src) + ']';
                node.replaceWith(a);
            }
        });
        return md;
    }

    function toHtml(text) {
        if (!setup() || !window.DOMPurify) return '<pre>' + esc(text) + '</pre>';
        return DOMPurify.sanitize(md.render(String(text)), {
            ADD_TAGS: ['semantics', 'annotation'],
            ADD_ATTR: ['target', 'encoding'],
            FORBID_TAGS: ['style', 'form'],
        });
    }

    var mermaidLoading = null, mermaidId = 0;

    function loadMermaid() {
        if (!mermaidLoading)
            mermaidLoading = new Promise(function (resolve, reject) {
                var s = document.createElement('script');
                s.src = MERMAID;
                s.onload = function () {
                    mermaid.initialize({ startOnLoad: false, securityLevel: 'strict',
                        theme: (window.StudioTheme ? StudioTheme.isDark() : matchMedia('(prefers-color-scheme: dark)').matches) ? 'dark' : 'default' });
                    resolve();
                };
                s.onerror = reject;
                document.head.appendChild(s);
            });
        return mermaidLoading;
    }

    function diagrams(el) {
        el.querySelectorAll('.code-block[data-lang="mermaid"]:not([data-drawn])').forEach(function (block) {
            block.setAttribute('data-drawn', '1');
            var src = block.querySelector('code').textContent;
            loadMermaid().then(function () {
                return mermaid.render('mmd' + (++mermaidId), src);
            }).then(function (r) {
                var d = document.createElement('div');
                d.className = 'diagram';
                d.innerHTML = r.svg;
                block.parentNode.insertBefore(d, block);
                var det = document.createElement('details');
                det.className = 'diagram-source';
                det.innerHTML = '<summary>Diagram source</summary>';
                block.parentNode.insertBefore(det, block);
                det.appendChild(block);
            }).catch(function () { /* leave the source showing */ });
        });
    }

    function highlight(node) {
        if (!window.Prism || !node.querySelectorAll) return;
        node.querySelectorAll('pre code[class*="language-"]').forEach(function (c) {
            if (!c.classList.contains('language-none')) Prism.highlightElement(c);
        });
    }

    /* replace only the blocks that differ from last time, so a selection or
       scroll position inside finished blocks survives streaming */
    function render(el, text, final) {
        var tpl = document.createElement('template');
        tpl.innerHTML = toHtml(text);
        var next = Array.prototype.slice.call(tpl.content.childNodes)
                        .filter(function (n) { return n.nodeType === 1 || n.textContent.trim(); });
        for (var i = 0; i < next.length; i++) {
            var src = next[i].outerHTML || next[i].textContent;
            var have = el.children[i];
            if (have && have._src === src) continue;
            var node = next[i];
            if (node.nodeType !== 1) {
                node = document.createElement('p');
                node.textContent = next[i].textContent;
            }
            node._src = src;
            if (have) el.replaceChild(node, have); else el.appendChild(node);
            highlight(node);
        }
        while (el.children.length > next.length) el.removeChild(el.lastChild);
        if (final) diagrams(el);
    }

    return { render: render, toHtml: toHtml, escape: esc };
})();
