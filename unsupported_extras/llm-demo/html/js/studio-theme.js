/* Rampart Studio's theme switch: Auto (the system's), Light or Dark, kept in this browser and
   shared by every page.  Load it in <head>, not deferred, so the choice applies before the page
   draws; every button with class "theme-toggle" then shows the current theme and cycles it.
   Pages that draw in colour themselves (diagrams) can ask StudioTheme.isDark() and listen for the
   "studio-theme" event on window. */
(function () {
    'use strict';
    var KEY = 'studio-theme', OLD_KEY = 'ris-theme', root = document.documentElement;

    function stored() {
        try {
            var t = localStorage.getItem(KEY) || localStorage.getItem(OLD_KEY);
            return t === 'light' || t === 'dark' ? t : 'auto';
        } catch (e) { return 'auto'; }
    }
    function apply(t) {
        if (t === 'light' || t === 'dark') root.setAttribute('data-theme', t);
        else root.removeAttribute('data-theme');
    }
    apply(stored());

    function svg(body) {
        return '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" ' +
               'stroke-linejoin="round" aria-hidden="true">' + body + '</svg>';
    }
    var THEMES = [
        { id: 'auto', name: 'Auto (follows your system)',
          icon: svg('<circle cx="12" cy="12" r="9"/><path d="M12 3a9 9 0 0 1 0 18z" fill="currentColor"/>') },
        { id: 'light', name: 'Light',
          icon: svg('<circle cx="12" cy="12" r="4"/><path d="M12 2v2M12 20v2M4.9 4.9l1.4 1.4M17.7 17.7l1.4 1.4M2 12h2M20 12h2M4.9 19.1l1.4-1.4M17.7 6.3l1.4-1.4"/>') },
        { id: 'dark', name: 'Dark',
          icon: svg('<path d="M20 14.5A8 8 0 0 1 9.5 4a8 8 0 1 0 10.5 10.5z"/>') }
    ];
    function index() {
        var t = stored();
        for (var i = 0; i < THEMES.length; i++) if (THEMES[i].id === t) return i;
        return 0;
    }
    function show(b) {
        var i = index(), t = THEMES[i], next = THEMES[(i + 1) % THEMES.length];
        b.innerHTML = t.icon;
        b.title = 'Theme: ' + t.name + '. Click for ' + next.name.replace(/ \(.*/, '') + '.';
        b.setAttribute('aria-label', b.title);
    }
    function set(id) {
        try {
            if (id === 'auto') localStorage.removeItem(KEY); else localStorage.setItem(KEY, id);
            localStorage.removeItem(OLD_KEY);
        } catch (e) {}
        apply(id);
        var all = document.querySelectorAll('.theme-toggle');
        for (var i = 0; i < all.length; i++) show(all[i]);
        try { window.dispatchEvent(new CustomEvent('studio-theme', { detail: id })); } catch (e) {}
    }
    function wire() {
        var all = document.querySelectorAll('.theme-toggle');
        for (var i = 0; i < all.length; i++) (function (b) {
            if (b._themeWired) return;
            b._themeWired = true;
            if (!b.type) b.type = 'button';
            show(b);
            b.addEventListener('click', function () { set(THEMES[(index() + 1) % THEMES.length].id); });
        })(all[i]);
    }
    if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', wire);
    else wire();

    /* the system's setting changing while Auto is chosen */
    try {
        matchMedia('(prefers-color-scheme: dark)').addEventListener('change', function () {
            if (stored() === 'auto') window.dispatchEvent(new CustomEvent('studio-theme', { detail: 'auto' }));
        });
    } catch (e) {}

    window.StudioTheme = {
        current: stored,
        isDark: function () {
            var t = stored();
            return t === 'dark' || (t === 'auto' && window.matchMedia && matchMedia('(prefers-color-scheme: dark)').matches);
        },
        wire: wire
    };
})();
