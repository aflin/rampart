/* rampart-treesitter test suite.
 *
 * Verifies the module loads, exposes the expected languages, refuses
 * languages that are bundled-but-not-exposed (yaml/toml/markdown),
 * and parses + extracts the expected symbols from a sample file per
 * supported language. Sample files live in ./treesitter-tests/.
 *
 * Asserts: total symbol count + every (name, kind, line) tuple. If a
 * grammar bumps line numbers or changes a node type, this catches it.
 *
 * Expected arrays are baselines captured from running the current
 * module against the sample files. Re-baseline by running the
 * `gen_expected.js` helper (kept in /tmp/ during the original test
 * authoring) when a grammar update intentionally shifts symbols.
 */
rampart.globalize(rampart.utils);
var ts = require('rampart-treesitter');

var testFeature = new (require('./test-feature.js'))({prefix: "treesitter"});

var SAMPLES_DIR = process.scriptPath + '/treesitter-tests';

function readSample(filename) {
    return sprintf('%s', readFile(SAMPLES_DIR + '/' + filename));
}

/* Assert: result shape is {symbols, hasErrors}, hasErrors is false
 * for valid samples, total count matches AND every expected
 * (name, kind, line) appears in symbols. Order-independent.
 * Verbose-on-fail so the user can see what changed. */
function assertSymbols(result, expected) {
    if (!result || typeof result !== 'object' || !Array.isArray(result.symbols)) {
        printf("\n  [bad return shape — expected {symbols, hasErrors}]\n");
        return false;
    }
    if (result.hasErrors) {
        printf("\n  [unexpected hasErrors=true on a clean sample]\n");
        return false;
    }
    var syms = result.symbols;
    if (syms.length !== expected.length) {
        printf("\n  [count mismatch: got %d, expected %d]\n",
               syms.length, expected.length);
        return false;
    }
    var ok = true;
    expected.forEach(function(e) {
        var match = syms.some(function(s) {
            return s.name === e.name && s.kind === e.kind && s.line === e.line;
        });
        if (!match) {
            printf("\n  [missing expected: %J]", e);
            ok = false;
        }
    });
    if (!ok) printf("\n");
    return ok;
}

/* ========== module surface ========== */

testFeature("module loads", function() {
    return typeof ts.extractSymbols === 'function'
        && Array.isArray(ts.languages)
        && ts.languages.length > 0;
});

testFeature("all expected languages exposed", function() {
    /* ts.languages reports every bundled grammar — extractSymbols
     * subset PLUS the parse-only ones (yaml, toml, markdown,
     * markdown_inline, elixir). parse() works for all of these;
     * extractSymbols works for the first group only. */
    var want = ['javascript','c','cpp','python','java','go','rust',
                'typescript','tsx','csharp','ruby','bash','kotlin',
                'php','swift','lua','dart','scala','haskell','ocaml','css',
                'yaml','toml','markdown','markdown_inline','elixir'];
    if (ts.languages.length !== want.length) {
        printf("\n  [got %d langs: %J]", ts.languages.length, ts.languages);
        return false;
    }
    return want.every(function(l){ return ts.languages.indexOf(l) >= 0; });
});

/* ========== negative path ========== */

testFeature("throws on unknown language", function() {
    try { ts.extractSymbols('foo', 'nonsense-lang'); return false; }
    catch(e) { return /unsupported/i.test(e.message); }
});

testFeature("yaml: extractSymbols throws (parse-only)", function() {
    if (ts.languages.indexOf('yaml') < 0) return false;
    try { ts.extractSymbols('a: 1', 'yaml'); return false; }
    catch(e) { return /bundled but not exposed/i.test(e.message); }
});

testFeature("toml: extractSymbols throws (parse-only)", function() {
    if (ts.languages.indexOf('toml') < 0) return false;
    try { ts.extractSymbols('[a]\nx=1', 'toml'); return false; }
    catch(e) { return /bundled but not exposed/i.test(e.message); }
});

testFeature("markdown: extractSymbols throws (parse-only)", function() {
    if (ts.languages.indexOf('markdown') < 0) return false;
    try { ts.extractSymbols('# heading', 'markdown'); return false; }
    catch(e) { return /bundled but not exposed/i.test(e.message); }
});

testFeature("elixir: extractSymbols throws (parse-only)", function() {
    /* elixir's `def foo` parses as a `call` node — the grammar
     * intentionally doesn't distinguish defs from generic function
     * calls. Available via parse() instead. */
    if (ts.languages.indexOf('elixir') < 0) return false;
    try { ts.extractSymbols('def foo, do: :ok', 'elixir'); return false; }
    catch(e) { return /bundled but not exposed/i.test(e.message); }
});

testFeature("throws without source arg", function() {
    try { ts.extractSymbols(undefined, 'javascript'); return false; }
    catch(e) { return true; }
});

testFeature("throws without language arg", function() {
    try { ts.extractSymbols('var x = 1;'); return false; }
    catch(e) { return true; }
});

/* ========== parse-error surface ========== */

testFeature("returns {symbols, hasErrors} wrapper", function() {
    var r = ts.extractSymbols('function foo() {}', 'javascript');
    return r && Array.isArray(r.symbols) && typeof r.hasErrors === 'boolean';
});

testFeature("hasErrors=false on valid input", function() {
    var r = ts.extractSymbols('function foo() {}', 'javascript');
    return r.hasErrors === false && r.symbols.length === 1;
});

testFeature("hasErrors=true on broken input", function() {
    var r = ts.extractSymbols('function foo() { @#$%^', 'javascript');
    return r.hasErrors === true;
});

testFeature("strict=true throws on broken input", function() {
    try {
        ts.extractSymbols('function foo() { @#$%^', 'javascript', {strict: true});
        return false;
    } catch (e) { return /parse error/i.test(e.message); }
});

testFeature("strict=true returns clean on valid input", function() {
    try {
        var r = ts.extractSymbols('function foo() {}', 'javascript', {strict: true});
        return r.hasErrors === false && r.symbols.length === 1;
    } catch (e) { return false; }
});

testFeature("strict=false returns partial on broken input", function() {
    /* Partial result expected — tree-sitter recovers and surfaces
     * whatever it can. hasErrors=true tells the caller it's incomplete. */
    var r = ts.extractSymbols(
        'function foo() { @#$%^\nfunction bar() { return 2; }', 'javascript');
    return r.hasErrors === true && Array.isArray(r.symbols);
});

/* ========== parse() ========== */

testFeature("parse: returns root with type/line/children", function() {
    var t = ts.parse('function foo() {}', 'javascript');
    return t.type === 'program'
        && t.line === 1
        && t.column === 1
        && Array.isArray(t.children)
        && t.children.length === 1
        && t.children[0].type === 'function_declaration';
});

testFeature("parse: nested children walked recursively", function() {
    var t = ts.parse('class C { m() {} }', 'javascript');
    var cls = t.children[0];
    return cls.type === 'class_declaration'
        && cls.children.length > 0
        /* Drill into the class body until we find the method def. */
        && JSON.stringify(t).indexOf('method_definition') > 0;
});

testFeature("parse: hasError=true on broken input", function() {
    var t = ts.parse('function foo() { @#$%^', 'javascript');
    return t.hasError === true;
});

testFeature("parse: strict=true throws on broken input", function() {
    try { ts.parse('function foo() { @#$%^', 'javascript', {strict: true}); return false; }
    catch (e) { return /parse error/i.test(e.message); }
});

testFeature("parse: works on parse-only grammar (yaml)", function() {
    var t = ts.parse('foo:\n  bar: 1\n', 'yaml');
    return t.type === 'stream' && t.hasError === false;
});

testFeature("parse: works on parse-only grammar (toml)", function() {
    var t = ts.parse('[section]\nfoo = "bar"\n', 'toml');
    return Array.isArray(t.children) && t.hasError === false;
});

testFeature("parse: works on parse-only grammar (markdown)", function() {
    var t = ts.parse('# hi\n\nparagraph\n', 'markdown');
    return Array.isArray(t.children) && t.hasError === false;
});

testFeature("parse: includeText attaches src slice per node", function() {
    var t = ts.parse('var x = 1;', 'javascript', {includeText: true});
    return typeof t.text === 'string' && t.text.indexOf('var x = 1') === 0;
});

testFeature("parse: omits text by default", function() {
    var t = ts.parse('var x = 1;', 'javascript');
    return typeof t.text === 'undefined';
});

testFeature("parse: includeUnnamed includes punct nodes", function() {
    /* Named-only walk skips '{' / '}' / ';' etc.; includeUnnamed
     * surfaces them as children too. The function body should have
     * MORE children with the flag than without. */
    var named  = ts.parse('function foo() { return 1; }', 'javascript');
    var allKids = ts.parse('function foo() { return 1; }', 'javascript', {includeUnnamed: true});
    /* Count total nodes via JSON length as a coarse comparison. */
    return JSON.stringify(allKids).length > JSON.stringify(named).length;
});

testFeature("parse: throws on unknown language", function() {
    try { ts.parse('foo', 'nonsense'); return false; }
    catch (e) { return /unsupported/i.test(e.message); }
});

testFeature("parse: throws without source arg", function() {
    try { ts.parse(undefined, 'javascript'); return false; }
    catch (e) { return true; }
});

/* ========== extract() ========== */

/* First index of a symbol with the given name (findIndex is ES6 —
 * avoid it for older-engine safety, matching the rest of this file). */
function idxByName(syms, name) {
    for (var i = 0; i < syms.length; i++)
        if (syms[i].name === name) return i;
    return -1;
}

testFeature("extract: method present, retained source stays hidden", function() {
    var r = ts.extractSymbols('function foo() { return 1; }', 'javascript');
    /* the retained source is a hidden symbol — it must not surface in
     * Object.keys; only symbols/hasErrors/extract are visible. */
    var keys = Object.keys(r).sort();
    return typeof r.extract === 'function'
        && JSON.stringify(keys) === '["extract","hasErrors","symbols"]';
});

testFeature("extract: by index returns the symbol's source slice", function() {
    var src = 'function add(a, b) { return a + b; }';
    var r = ts.extractSymbols(src, 'javascript');
    var s = r.symbols[0];
    var got = r.extract(0);
    return got === src.substring(s.startByte, s.endByte)   /* ASCII: char==byte */
        && got.indexOf('function add') === 0
        && got.charAt(got.length - 1) === '}';
});

testFeature("extract: by name matches extract by index", function() {
    var r = ts.extractSymbols(readSample('javascript.js'), 'javascript');
    var idx = idxByName(r.symbols, 'add');
    return idx >= 0 && r.extract('add') === r.extract(idx);
});

testFeature("extract: slice equals a byte-range readFile of the source", function() {
    /* The intended use: identical bytes to readFile(path, start, len).
     * Proves the offsets index the same buffer with no drift. */
    var r = ts.extractSymbols(readSample('javascript.js'), 'javascript');
    var idx = idxByName(r.symbols, 'topLevelLast');
    var s = r.symbols[idx];
    var fromFile = readFile(SAMPLES_DIR + '/javascript.js',
                            s.startByte, s.endByte - s.startByte, true);
    return r.extract(idx) === fromFile
        && r.extract('topLevelLast') === fromFile;
});

testFeature("extract: by name returns the first match on duplicates", function() {
    /* javascript.js has two 'constructor' method_definitions (Greeter
     * line 13, FancyGreeter line 25); the name form returns the first. */
    var r = ts.extractSymbols(readSample('javascript.js'), 'javascript');
    var first = idxByName(r.symbols, 'constructor');
    return first >= 0 && r.extract('constructor') === r.extract(first);
});

testFeature("extract: throws on out-of-range index", function() {
    var r = ts.extractSymbols('function foo() {}', 'javascript');
    try { r.extract(999); return false; }
    catch (e) { return /no symbol at index/i.test(e.message); }
});

testFeature("extract: throws on unknown name", function() {
    var r = ts.extractSymbols('function foo() {}', 'javascript');
    try { r.extract('nope'); return false; }
    catch (e) { return /no symbol named/i.test(e.message); }
});

/* ========== expected baselines (inline; generated from samples) ========== */

var expected_javascript = [
    {name: "add", kind: "function_declaration", line: 4},
    {name: "noArgs", kind: "function_declaration", line: 8},
    {name: "Greeter", kind: "class_declaration", line: 12},
    {name: "constructor", kind: "method_definition", line: 13},
    {name: "greet", kind: "method_definition", line: 16},
    {name: "farewell", kind: "method_definition", line: 19},
    {name: "FancyGreeter", kind: "class_declaration", line: 24},
    {name: "constructor", kind: "method_definition", line: 25},
    {name: "greet", kind: "method_definition", line: 29},
    /* functions held in a variable are definitions too (as in tree-sitter's
     * own tags.scm), named by the variable */
    {name: "anon", kind: "function_expression", line: 36},
    {name: "arrow", kind: "arrow_function", line: 37},
    {name: "topLevelLast", kind: "function_declaration", line: 39}
];

var expected_c = [
    {name: "add", kind: "function_definition", line: 9},
    {name: "read_record", kind: "function_definition", line: 13},
    {name: "Point", kind: "struct_specifier", line: 17},
    {name: "Color", kind: "enum_specifier", line: 22},
    {name: "Wrapper", kind: "type_definition", line: 24},
    {name: "Wrapper", kind: "struct_specifier", line: 24},
    /* QUIRK: typedef-wrapped anonymous struct yields both a type_definition
     * (with the typedef name) AND a phantom struct_specifier with name
     * '(anonymous)'. Locking in current behavior. */
    {name: "AnonPoint", kind: "type_definition", line: 31},
    {name: "(anonymous)", kind: "struct_specifier", line: 31},
    {name: "Variant", kind: "union_specifier", line: 36},
    {name: "callback_id", kind: "type_definition", line: 41},
    {name: "main", kind: "function_definition", line: 43},
    /* line 44 `struct Point p = {1, 2};` uses the type; not listed */
    /* Typedef-return-type fix: the function name is "fancy_returner",
     * NOT "my_ret_t" (the return type). Before the walk_collect fix
     * this row would have shown name="my_ret_t". */
    {name: "my_ret_t", kind: "type_definition", line: 52},
    {name: "fancy_returner", kind: "function_definition", line: 54},
    /* Pointer return with typedef-able type. The pointer_declarator
     * descent in c_proto_declarator (mirrored implicitly in
     * function_definition narrowing) lets us find the function name. */
    {name: "typed_ptr_returner", kind: "function_definition", line: 61},
    /* Function PROTOTYPES — kind="function_declaration" distinguishes
     * them from the body-containing function_definition. */
    {name: "prototype_a", kind: "function_declaration", line: 68},
    {name: "prototype_b", kind: "function_declaration", line: 69},
    {name: "prototype_c", kind: "function_declaration", line: 70},
    /* some_global_var / another_var / an_extern_var on lines 75-77
     * are variable declarations — they must NOT appear here. The
     * c_proto_declarator function rejects them because their
     * declarator is not a function_declarator. */
    /* #define macros — both forms captured. preproc_def for
     * object-like macros (no parens), preproc_function_def for
     * function-like macros. */
    {name: "MAX_BUFFER_SIZE", kind: "preproc_def",          line: 83},
    {name: "VERSION_STRING",  kind: "preproc_def",          line: 84},
    {name: "SQUARE",          kind: "preproc_function_def", line: 85},
    {name: "MIN_VAL",         kind: "preproc_function_def", line: 86}
];

var expected_cpp = [
    {name: "app", kind: "namespace_definition", line: 10},
    {name: "Greeter", kind: "class_specifier", line: 12},
    {name: "Greeter", kind: "function_definition", line: 14},
    /* Out-of-class method def `std::string Greeter::greet()` resolves
     * the function name (not the namespace prefix). */
    {name: "greet", kind: "function_definition", line: 21},
    {name: "Point", kind: "struct_specifier", line: 25},
    {name: "Color", kind: "enum_specifier", line: 30},
    /* typedefs are named from their declarator */
    {name: "callback_id", kind: "type_definition", line: 32},
    /* TEMPLATE fix: `T identity(T)` correctly extracts 'identity', not 'T'. */
    {name: "identity", kind: "function_definition", line: 36},
    {name: "make_range", kind: "function_definition", line: 41},
    {name: "main", kind: "function_definition", line: 47}
];

var expected_python = [
    {name: "hello", kind: "function_definition", line: 8},
    {name: "no_args", kind: "function_definition", line: 12},
    {name: "Greeter", kind: "class_definition", line: 15},
    {name: "__init__", kind: "function_definition", line: 16},
    {name: "greet", kind: "function_definition", line: 19},
    {name: "farewell", kind: "function_definition", line: 22},
    {name: "factory", kind: "function_definition", line: 26},
    {name: "FancyGreeter", kind: "class_definition", line: 29},
    {name: "__init__", kind: "function_definition", line: 30},
    {name: "greet", kind: "function_definition", line: 34},
    /* Decorated functions surface via the recursive walk inside
     * decorated_definition; no explicit decorated_definition row. */
    {name: "decorated", kind: "function_definition", line: 38},
    {name: "double_decorated", kind: "function_definition", line: 43},
    {name: "top_level_last", kind: "function_definition", line: 46}
];

var expected_java = [
    {name: "Greeter", kind: "class_declaration", line: 8},
    {name: "Greeter", kind: "constructor_declaration", line: 11},
    {name: "greet", kind: "method_declaration", line: 15},
    {name: "farewell", kind: "method_declaration", line: 19},
    {name: "factory", kind: "method_declaration", line: 23},
    {name: "GreeterImpl", kind: "class_declaration", line: 28},
    {name: "GreeterImpl", kind: "constructor_declaration", line: 29},
    {name: "onEvent", kind: "method_declaration", line: 32},
    {name: "Listener", kind: "interface_declaration", line: 38},
    {name: "onEvent", kind: "method_declaration", line: 39},
    {name: "Color", kind: "enum_declaration", line: 42},
    {name: "isWarm", kind: "method_declaration", line: 44},
    {name: "MyAnnotation", kind: "annotation_type_declaration", line: 47},
    {name: "Point", kind: "record_declaration", line: 51}
];

var expected_go = [
    {name: "Add", kind: "function_declaration", line: 10},
    {name: "noArgs", kind: "function_declaration", line: 14},
    {name: "Point", kind: "type_spec", line: 18},
    {name: "Magnitude", kind: "method_declaration", line: 22},
    {name: "Scale", kind: "method_declaration", line: 26},
    {name: "Greeter", kind: "type_spec", line: 31},
    {name: "StringList", kind: "type_spec", line: 35},
    {name: "TopLevelLast", kind: "function_declaration", line: 39},
    {name: "main", kind: "function_declaration", line: 43}
];

var expected_rust = [
    {name: "add", kind: "function_item", line: 9},
    {name: "no_args", kind: "function_item", line: 13},
    {name: "Point", kind: "struct_item", line: 17},
    /* impl_item is intentionally NOT in LANGUAGES[]; methods inside it
     * still surface as function_items via the recursive walk. */
    {name: "new", kind: "function_item", line: 23},
    {name: "magnitude", kind: "function_item", line: 26},
    {name: "Color", kind: "enum_item", line: 31},
    {name: "Greet", kind: "trait_item", line: 37},
    {name: "helpers", kind: "mod_item", line: 41},
    {name: "util", kind: "function_item", line: 42},
    {name: "HELPER_NUM", kind: "const_item", line: 43},
    {name: "MY_CONST", kind: "const_item", line: 46},
    {name: "MY_STATIC", kind: "static_item", line: 48},
    {name: "IntMap", kind: "type_item", line: 50},
    {name: "say_hi", kind: "macro_definition", line: 52},
    {name: "top_level_last", kind: "function_item", line: 56}
];

var expected_typescript = [
    {name: "add", kind: "function_declaration", line: 5},
    {name: "noArgs", kind: "function_declaration", line: 9},
    {name: "Greeter", kind: "class_declaration", line: 13},
    {name: "constructor", kind: "method_definition", line: 15},
    {name: "greet", kind: "method_definition", line: 18},
    {name: "Listener", kind: "interface_declaration", line: 23},
    {name: "StringOrNum", kind: "type_alias_declaration", line: 27},
    {name: "Callback", kind: "type_alias_declaration", line: 29},
    {name: "Status", kind: "enum_declaration", line: 31},
    {name: "InlineEnum", kind: "enum_declaration", line: 37},
    {name: "topLevelLast", kind: "function_declaration", line: 42}
];

var expected_tsx = [
    {name: "Hello", kind: "function_declaration", line: 5},
    {name: "Counter", kind: "function_declaration", line: 9},
    {name: "Modal", kind: "class_declaration", line: 13},
    {name: "constructor", kind: "method_definition", line: 15},
    {name: "render", kind: "method_definition", line: 16},
    {name: "Props", kind: "interface_declaration", line: 23},
    {name: "Renderable", kind: "type_alias_declaration", line: 28},
    {name: "Theme", kind: "enum_declaration", line: 30},
    {name: "topLevelLast", kind: "function_declaration", line: 35}
];

var expected_csharp = [
    {name: "App.Sample", kind: "namespace_declaration", line: 9},
    {name: "Greeter", kind: "class_declaration", line: 11},
    {name: "Name", kind: "property_declaration", line: 12},
    {name: "Greeter", kind: "constructor_declaration", line: 14},
    {name: "Greet", kind: "method_declaration", line: 18},
    {name: "Factory", kind: "method_declaration", line: 20},
    {name: "Point", kind: "struct_declaration", line: 25},
    {name: "X", kind: "property_declaration", line: 26},
    {name: "Y", kind: "property_declaration", line: 27},
    {name: "Point", kind: "constructor_declaration", line: 28},
    {name: "IService", kind: "interface_declaration", line: 31},
    {name: "Run", kind: "method_declaration", line: 32},
    {name: "Color", kind: "enum_declaration", line: 35},
    {name: "PersonRecord", kind: "record_declaration", line: 37},
    {name: "EventHandler", kind: "delegate_declaration", line: 39}
];

var expected_ruby = [
    {name: "Greeter", kind: "class", line: 4},
    {name: "initialize", kind: "method", line: 5},
    {name: "greet", kind: "method", line: 9},
    {name: "farewell", kind: "method", line: 13},
    {name: "factory", kind: "singleton_method", line: 17},
    {name: "FancyGreeter", kind: "class", line: 22},
    {name: "initialize", kind: "method", line: 23},
    {name: "greet", kind: "method", line: 28},
    {name: "Greetings", kind: "module", line: 33},
    {name: "hello", kind: "singleton_method", line: 34},
    {name: "goodbye", kind: "singleton_method", line: 38},
    {name: "Nested", kind: "module", line: 42},
    {name: "deep", kind: "singleton_method", line: 43},
    {name: "top_level_method", kind: "method", line: 49}
];

var expected_bash = [
    {name: "add", kind: "function_definition", line: 6},
    {name: "no_args", kind: "function_definition", line: 10},
    {name: "greet", kind: "function_definition", line: 15},
    {name: "farewell", kind: "function_definition", line: 19},
    {name: "do_setup", kind: "function_definition", line: 24},
    {name: "cleanup", kind: "function_definition", line: 30}
];

var expected_kotlin = [
    {name: "Greeter", kind: "class_declaration", line: 8},
    {name: "greet", kind: "function_declaration", line: 9},
    {name: "farewell", kind: "function_declaration", line: 11},
    {name: "factory", kind: "function_declaration", line: 16},
    {name: "FancyGreeter", kind: "class_declaration", line: 20},
    {name: "decoratedGreet", kind: "function_declaration", line: 21},
    {name: "Greet", kind: "class_declaration", line: 24},
    {name: "greet", kind: "function_declaration", line: 25},
    {name: "Singleton", kind: "object_declaration", line: 28},
    {name: "constant", kind: "property_declaration", line: 29},
    {name: "doSomething", kind: "function_declaration", line: 30},
    {name: "Color", kind: "class_declaration", line: 33},
    {name: "UserMap", kind: "type_alias", line: 35},
    {name: "topLevel", kind: "function_declaration", line: 37},
    {name: "topLevelLast", kind: "function_declaration", line: 39}
];

var expected_php = [
    {name: "App\\Sample", kind: "namespace_definition", line: 8},
    {name: "Greeter", kind: "class_declaration", line: 10},
    {name: "__construct", kind: "method_declaration", line: 13},
    {name: "greet", kind: "method_declaration", line: 17},
    {name: "farewell", kind: "method_declaration", line: 21},
    {name: "factory", kind: "method_declaration", line: 25},
    {name: "Greetable", kind: "interface_declaration", line: 30},
    {name: "greet", kind: "method_declaration", line: 31},
    {name: "Loggable", kind: "trait_declaration", line: 34},
    {name: "log", kind: "method_declaration", line: 35},
    {name: "Status", kind: "enum_declaration", line: 40},
    {name: "topLevelFn", kind: "function_definition", line: 46},
    {name: "anotherFn", kind: "function_definition", line: 50}
];

var expected_swift = [
    {name: "Greeter", kind: "class_declaration", line: 9},
    {name: "name", kind: "property_declaration", line: 10},
    {name: "init", kind: "init_declaration", line: 12},
    {name: "greet", kind: "function_declaration", line: 16},
    {name: "farewell", kind: "function_declaration", line: 20},
    {name: "factory", kind: "function_declaration", line: 24},
    {name: "Listener", kind: "protocol_declaration", line: 29},
    /* Swift's grammar models `enum`, `struct`, and `class` under the
     * same class_declaration node type. */
    {name: "Color", kind: "class_declaration", line: 33},
    {name: "red", kind: "enum_entry", line: 34},
    {name: "green", kind: "enum_entry", line: 35},
    {name: "blue", kind: "enum_entry", line: 36},
    {name: "Point", kind: "class_declaration", line: 39},
    {name: "x", kind: "property_declaration", line: 40},
    {name: "y", kind: "property_declaration", line: 41},
    {name: "topLevel", kind: "function_declaration", line: 44},
    {name: "UserMap", kind: "typealias_declaration", line: 48},
    {name: "topLevelLast", kind: "function_declaration", line: 50}
];

var expected_lua = [
    {name: "add", kind: "function_declaration", line: 5},
    {name: "no_args", kind: "function_declaration", line: 9},
    /* Member-style `function M.method(x)` parses as a single
     * function_declaration with name "M.method". */
    {name: "M.method", kind: "function_declaration", line: 18},
    {name: "M.other", kind: "function_declaration", line: 22},
    {name: "helper", kind: "function_declaration", line: 27},
    {name: "top_level_last", kind: "function_declaration", line: 31}
];

var expected_dart = [
    {name: "Greeter", kind: "class_definition", line: 8},
    {name: "Greeter", kind: "constructor_signature", line: 11},
    /* Methods inside classes emit as function_signature, not
     * method_signature — we deliberately drop method_signature from
     * the LANGUAGES[] list to avoid double-counting the same symbol. */
    {name: "greet", kind: "function_signature", line: 13},
    {name: "farewell", kind: "function_signature", line: 15},
    {name: "factory", kind: "function_signature", line: 19},
    {name: "FancyGreeter", kind: "class_definition", line: 22},
    {name: "FancyGreeter", kind: "constructor_signature", line: 24},
    {name: "greet", kind: "function_signature", line: 27},
    {name: "Logger", kind: "mixin_declaration", line: 30},
    {name: "log", kind: "function_signature", line: 31},
    {name: "StringExt", kind: "extension_declaration", line: 36},
    {name: "reverse", kind: "function_signature", line: 37},
    {name: "Color", kind: "enum_declaration", line: 42},
    {name: "topLevel", kind: "function_signature", line: 44},
    {name: "topLevelLast", kind: "function_signature", line: 48}
];

var expected_scala = [
    {name: "App", kind: "object_definition", line: 8},
    {name: "main", kind: "function_definition", line: 9},
    {name: "Greeter", kind: "class_definition", line: 14},
    {name: "greet", kind: "function_definition", line: 15},
    {name: "farewell", kind: "function_definition", line: 17},
    {name: "FancyGreeter", kind: "class_definition", line: 22},
    {name: "greet", kind: "function_definition", line: 23},
    {name: "Logger", kind: "trait_definition", line: 26},
    {name: "log", kind: "function_declaration", line: 27},
    {name: "Named", kind: "trait_definition", line: 30},
    {name: "name", kind: "val_declaration", line: 31},
    {name: "display", kind: "function_definition", line: 32},
    {name: "Color", kind: "enum_definition", line: 35},
    {name: "StringMap", kind: "type_definition", line: 39},
    /* QUIRK: typed val_definition with type ascription
     * (`val constant: Int = 42`) lands as '(anonymous)' because the
     * binding pattern is structured differently from plain
     * `val foo = ...` in scala's grammar. */
    {name: "(anonymous)", kind: "val_definition", line: 41},
    {name: "topLevel", kind: "function_definition", line: 43},
    {name: "topLevelLast", kind: "function_definition", line: 45}
];

var expected_haskell = [
    {name: "Demo", kind: "module", line: 13},
    {name: "foo", kind: "signature", line: 15},
    /* QUIRK: tree-sitter-haskell uses the same `function` node type
     * for function definitions AND function-type expressions inside
     * signatures (e.g. `Int -> Int` is parsed as a `function` node).
     * Each type signature thus introduces a phantom `function` row
     * with name like "Int", "String", or the type variable. Locked
     * in here. */
    {name: "Int", kind: "function", line: 15},
    {name: "foo", kind: "function", line: 16},
    {name: "bar", kind: "signature", line: 18},
    {name: "String", kind: "function", line: 18},
    {name: "String", kind: "function", line: 18},
    {name: "bar", kind: "function", line: 19},
    {name: "Color", kind: "data_type", line: 21},
    {name: "Wrap", kind: "newtype", line: 23},
    {name: "Greet", kind: "class", line: 27},
    {name: "greet", kind: "signature", line: 28},
    {name: "a", kind: "function", line: 28},
    {name: "Greet", kind: "instance", line: 30},
    {name: "greet", kind: "function", line: 31},
    {name: "topLevelLast", kind: "signature", line: 33}
];

var expected_ocaml = [
    {name: "add", kind: "value_definition", line: 7},
    {name: "no_args", kind: "value_definition", line: 9},
    {name: "color", kind: "type_binding", line: 11},
    {name: "point", kind: "type_binding", line: 13},
    {name: "M", kind: "module_binding", line: 15},
    {name: "bar", kind: "value_definition", line: 16},
    {name: "baz", kind: "value_definition", line: 17},
    {name: "Other", kind: "module_binding", line: 20},
    {name: "helper", kind: "value_definition", line: 21},
    /* Exception names extract via the constructor_name fallback
     * (exceptions are constructors in OCaml). */
    {name: "NotFound", kind: "exception_definition", line: 24},
    {name: "InvalidInput", kind: "exception_definition", line: 25},
    {name: "top_level_last", kind: "value_definition", line: 27}
];

var expected_css = [
    /* For rule_set the "name" is the first selector descendant —
     * class_selector / id_selector / tag_name / pseudo_class_selector.
     * Compound selectors like .button.primary parse as a single
     * class_selector node spanning the whole compound. */
    {name: ".button", kind: "rule_set", line: 7},
    {name: ".button.primary", kind: "rule_set", line: 12},
    {name: "#main-nav", kind: "rule_set", line: 17},
    {name: "h1", kind: "rule_set", line: 22},
    {name: "h2", kind: "rule_set", line: 27},
    {name: "a:hover", kind: "rule_set", line: 32},
    {name: ":root", kind: "rule_set", line: 37},
    {name: "fadeIn", kind: "keyframes_statement", line: 43},
    {name: "slideOut", kind: "keyframes_statement", line: 48},
    /* @media wraps inner rule_sets; both the media_statement (with the
     * inner selector as its name, found via recursion) AND the inner
     * rule_set itself surface. */
    {name: ".button", kind: "media_statement", line: 54},
    {name: ".button", kind: "rule_set", line: 55}
];

/* ========== per-language extraction tests ========== */

testFeature("javascript: 12 symbols", function() {
    return assertSymbols(ts.extractSymbols(readSample('javascript.js'), 'javascript'),
                         expected_javascript);
});

testFeature("c: 21 symbols returned", function() {
    return assertSymbols(ts.extractSymbols(readSample('c.c'), 'c'),
                         expected_c);
});

testFeature("cpp: 10 symbols (template name fix)", function() {
    return assertSymbols(ts.extractSymbols(readSample('cpp.cpp'), 'cpp'),
                         expected_cpp);
});

testFeature("python: 13 symbols (decorated fns)", function() {
    return assertSymbols(ts.extractSymbols(readSample('python.py'), 'python'),
                         expected_python);
});

testFeature("java: 14 symbols (record, annotation)", function() {
    return assertSymbols(ts.extractSymbols(readSample('java.java'), 'java'),
                         expected_java);
});

testFeature("go: 9 symbols (type_spec)", function() {
    return assertSymbols(ts.extractSymbols(readSample('go.go'), 'go'),
                         expected_go);
});

testFeature("rust: 15 symbols (impl methods via recursion)", function() {
    return assertSymbols(ts.extractSymbols(readSample('rust.rs'), 'rust'),
                         expected_rust);
});

testFeature("typescript: 11 symbols (aliases, enums)", function() {
    return assertSymbols(ts.extractSymbols(readSample('typescript.ts'), 'typescript'),
                         expected_typescript);
});

testFeature("tsx: 9 symbols (JSX bodies ok)", function() {
    return assertSymbols(ts.extractSymbols(readSample('tsx.tsx'), 'tsx'),
                         expected_tsx);
});

testFeature("csharp: 15 symbols (record, delegate)", function() {
    return assertSymbols(ts.extractSymbols(readSample('csharp.cs'), 'csharp'),
                         expected_csharp);
});

testFeature("ruby: 14 symbols (singleton methods)", function() {
    return assertSymbols(ts.extractSymbols(readSample('ruby.rb'), 'ruby'),
                         expected_ruby);
});

testFeature("bash: 6 symbols (both fn syntaxes)", function() {
    return assertSymbols(ts.extractSymbols(readSample('bash.sh'), 'bash'),
                         expected_bash);
});

testFeature("kotlin: 15 symbols (object, typealias)", function() {
    return assertSymbols(ts.extractSymbols(readSample('kotlin.kt'), 'kotlin'),
                         expected_kotlin);
});

testFeature("php: 13 symbols (trait, enum)", function() {
    return assertSymbols(ts.extractSymbols(readSample('php.php'), 'php'),
                         expected_php);
});

testFeature("swift: 17 symbols (enum entries)", function() {
    return assertSymbols(ts.extractSymbols(readSample('swift.swift'), 'swift'),
                         expected_swift);
});

testFeature("lua: 6 symbols (incl member-style)", function() {
    return assertSymbols(ts.extractSymbols(readSample('lua.lua'), 'lua'),
                         expected_lua);
});

testFeature("dart: 15 symbols (mixin, extension)", function() {
    return assertSymbols(ts.extractSymbols(readSample('dart.dart'), 'dart'),
                         expected_dart);
});

testFeature("scala: 17 symbols (object, trait, enum)", function() {
    return assertSymbols(ts.extractSymbols(readSample('scala.scala'), 'scala'),
                         expected_scala);
});

testFeature("haskell: 16 symbols (phantom fn rows)", function() {
    return assertSymbols(ts.extractSymbols(readSample('haskell.hs'), 'haskell'),
                         expected_haskell);
});

testFeature("ocaml: 12 symbols (let, type, module, exn)", function() {
    return assertSymbols(ts.extractSymbols(readSample('ocaml.ml'), 'ocaml'),
                         expected_ocaml);
});

testFeature("css: 11 symbols (selectors, @keyframes)", function() {
    return assertSymbols(ts.extractSymbols(readSample('css.css'), 'css'),
                         expected_css);
});

/* ========== query() ========== */

var QSRC = 'function a(){ foo(1); bar(2); obj.foo(3); }\nfunction b(){ foo(4); }\n';

testFeature("query: captures with text and positions", function() {
    var r = ts.query(QSRC, 'javascript', '(call_expression function: (identifier) @fn)');
    var names = r.matches.map(function(m){ return m.captures[0].text; });
    var c = r.matches[2].captures[0];
    return JSON.stringify(names) === '["foo","bar","foo"]'
        && r.hasErrors === false && r.truncated === false
        && c.name === 'fn' && c.type === 'identifier'
        && c.line === 2 && c.column === 15 && c.endLine === 2 && c.endColumn === 18
        && QSRC.substring(c.startByte, c.endByte) === 'foo';
});

testFeature("query: #eq? and #not-eq?", function() {
    var eq  = ts.query(QSRC, 'javascript', '((identifier) @x (#eq? @x "foo"))');
    var neq = ts.query(QSRC, 'javascript',
        '(call_expression function: (identifier) @x (#not-eq? @x "foo"))');
    return eq.matches.length === 2   /* identifiers only: obj.foo is a property */
        && neq.matches.length === 1 && neq.matches[0].captures[0].text === 'bar';
});

testFeature("query: #match? / #not-match? (POSIX extended regex)", function() {
    var m  = ts.query(QSRC, 'javascript',
        '(call_expression function: (identifier) @x (#match? @x "^b[a-z]+$"))');
    var nm = ts.query(QSRC, 'javascript',
        '(call_expression function: (identifier) @x (#not-match? @x "^f"))');
    return m.matches.length === 1 && m.matches[0].captures[0].text === 'bar'
        && nm.matches.length === 1 && nm.matches[0].captures[0].text === 'bar';
});

testFeature("query: #any-of? and #eq? between two captures", function() {
    var any = ts.query(QSRC, 'javascript',
        '(call_expression function: (identifier) @x (#any-of? @x "bar" "zzz"))');
    var two = ts.query('f(f); f(g);', 'javascript',
        '(call_expression function: (identifier) @a arguments: (arguments (identifier) @b) (#eq? @a @b))');
    return any.matches.length === 1
        && two.matches.length === 1 && two.matches[0].captures[1].text === 'f';
});

testFeature("query: _-prefixed captures are hidden, directives ignored", function() {
    var r = ts.query(QSRC, 'javascript',
        '(call_expression function: (identifier) @_f (#eq? @_f "bar") (#set! kind "x")) @call');
    return r.matches.length === 1 && r.matches[0].captures.length === 1
        && r.matches[0].captures[0].name === 'call'
        && r.matches[0].captures[0].text === 'bar(2)';
});

testFeature("query: limit sets truncated", function() {
    var r = ts.query(QSRC, 'javascript', '(identifier) @i', {limit: 2});
    return r.matches.length === 2 && r.truncated === true;
});

testFeature("query: startLine/endLine restrict the search", function() {
    var r = ts.query(QSRC, 'javascript', '(call_expression) @c', {startLine: 2, endLine: 2});
    return r.matches.length === 1 && r.matches[0].captures[0].text === 'foo(4)';
});

testFeature("query: unknown node type names the token and line", function() {
    try { ts.query(QSRC, 'javascript', '(call_expression)\n(call_expresion) @c'); return false; }
    catch (e) {
        return /unknown node type 'call_expresion'/.test(e.message)
            && /line 2, column 2/.test(e.message);
    }
});

testFeature("query: unknown field and syntax errors throw", function() {
    var f = false, s = false;
    try { ts.query(QSRC, 'javascript', '(call_expression callee: (_))'); }
    catch (e) { f = /unknown field name 'callee'/.test(e.message); }
    try { ts.query(QSRC, 'javascript', '(call_expression'); }
    catch (e) { s = /syntax error/.test(e.message); }
    return f && s;
});

testFeature("query: unsupported predicate and bad regex throw", function() {
    var p = false, r = false;
    try { ts.query(QSRC, 'javascript', '((identifier) @x (#is? @x local))'); }
    catch (e) { p = /unsupported predicate '#is\?'/.test(e.message); }
    try { ts.query(QSRC, 'javascript', '((identifier) @x (#match? @x "a("))'); }
    catch (e) { r = /bad regex/.test(e.message); }
    return p && r;
});

testFeature("query: works on parse-only grammar (yaml)", function() {
    var r = ts.query('a: 1\nb: 2\n', 'yaml', '(block_mapping_pair key: (_) @k)');
    return r.matches.length === 2 && r.matches[1].captures[0].text === 'b';
});

testFeature("query: strict throws on broken input", function() {
    try { ts.query('function foo() { @#$%^', 'javascript', '(identifier) @i', {strict: true}); return false; }
    catch (e) { return /parse error/i.test(e.message); }
});

/* ========== grammarInfo() ========== */

testFeature("grammarInfo: node types and fields", function() {
    var g = ts.grammarInfo('c');
    return g.nodeTypes.indexOf('call_expression') >= 0
        && g.nodeTypes.indexOf('function_definition') >= 0
        && g.fields.indexOf('declarator') >= 0
        && g.fields.indexOf('function') >= 0;
});

testFeature("grammarInfo: throws on unknown language", function() {
    try { ts.grammarInfo('nonsense'); return false; }
    catch (e) { return /unsupported/i.test(e.message); }
});

/* ========== extractReferences() ========== */

/* Expected references per fixture in ./treesitter-tests/refs/:
 * [name, kind, caller (null = outside any symbol), text on the line].
 * The line is found by searching the fixture for that text. */
var expected_refs = {
    c: ['c.c', [
        ['alpha', 'call', 'caller_fn', 'alpha(1)'],
        ['fp', 'member', 'caller_fn', 'p->fp(2)'],
        ['fp', 'member', 'caller_fn', 's.fp(3)'],
        ['delta', 'call', 'caller_fn', 'delta(epsilon(4))'],
        ['epsilon', 'call', 'caller_fn', 'delta(epsilon(4))']]],
    cpp: ['cpp.cpp', [
        ['alpha', 'call', 'run', 'alpha(1)'],
        ['beta', 'member', 'run', 'b->beta(2)'],
        ['helper', 'member', 'run', 'ns::helper(3)'],
        ['now', 'member', 'run', 'steady_clock::now()'],
        ['Gamma', 'new', 'run', 'new Gamma(4)'],
        ['Widget', 'new', 'run', 'Widget w(5, 6)'],
        ['delta', 'call', 'run', 'delta(epsilon(8))'],
        ['epsilon', 'call', 'run', 'delta(epsilon(8))'],
        ['cleanup', 'call', '~Box', 'cleanup()']]],
    javascript: ['javascript.js', [
        ['alpha', 'call', 'caller_fn', 'alpha(1)'],
        ['beta', 'member', 'caller_fn', 'obj.beta(2)'],
        ['Gamma', 'new', 'caller_fn', 'new Gamma(3)'],
        ['delta', 'call', 'caller_fn', 'delta(epsilon(4))'],
        ['epsilon', 'call', 'caller_fn', 'delta(epsilon(4))'],
        ['gamma', 'member', 'run', 'this.gamma(5)'],
        ['inner', 'call', 'meth', 'inner(6)'],
        ['step', 'call', 'gen', 'step(7)'],
        ['zeta', 'call', null, 'zeta(8)']]],
    typescript: ['typescript.ts', [
        ['alpha', 'call', 'caller_fn', 'alpha(1)'],
        ['beta', 'member', 'caller_fn', 'obj.beta(2)'],
        ['Gamma', 'new', 'caller_fn', 'new Gamma(3)'],
        ['delta', 'call', 'caller_fn', 'delta(epsilon(4))'],
        ['epsilon', 'call', 'caller_fn', 'delta(epsilon(4))'],
        ['gamma', 'member', 'run', 'this.gamma(5)'],
        ['zeta', 'call', null, 'zeta(8)']]],
    tsx: ['tsx.tsx', [
        ['alpha', 'call', 'Caller', 'alpha(1)'],
        ['beta', 'member', 'Caller', 'props.beta(2)'],
        ['delta', 'call', 'Caller', 'delta(epsilon(4))'],
        ['epsilon', 'call', 'Caller', 'delta(epsilon(4))'],
        ['zeta', 'call', null, 'zeta(8)']]],
    python: ['python.py', [
        ['alpha', 'call', 'caller_fn', 'alpha(1)'],
        ['beta', 'member', 'caller_fn', 'obj.beta(2)'],
        ['delta', 'call', 'caller_fn', 'delta(epsilon(4))'],
        ['epsilon', 'call', 'caller_fn', 'delta(epsilon(4))'],
        ['gamma', 'member', 'run', 'self.gamma(5)'],
        ['decor', 'call', null, '@decor(6)'],
        ['zeta', 'call', null, 'zeta(7)']]],
    java: ['java.java', [
        ['alpha', 'call', 'run', 'alpha(1)'],
        ['beta', 'member', 'run', 'b.beta(2)'],
        ['Gamma', 'new', 'run', 'new Gamma(3)'],
        ['HashMap', 'new', 'run', 'new HashMap'],
        ['delta', 'call', 'run', 'delta(epsilon(4))'],
        ['epsilon', 'call', 'run', 'delta(epsilon(4))']]],
    go: ['go.go', [
        ['alpha', 'call', 'callerFn', 'alpha(1)'],
        ['Beta', 'member', 'callerFn', 'obj.Beta(2)'],
        ['Println', 'member', 'callerFn', 'fmt.Println(3)'],
        ['delta', 'call', 'callerFn', 'delta(epsilon(4))'],
        ['epsilon', 'call', 'callerFn', 'delta(epsilon(4))'],
        ['gamma', 'member', 'Run', 'b.gamma(5)']]],
    rust: ['rust.rs', [
        ['alpha', 'call', 'caller_fn', 'alpha(1)'],
        ['beta', 'member', 'caller_fn', 'obj.beta(2)'],
        ['new', 'member', 'caller_fn', 'Gamma::new(3)'],
        ['println', 'macro', 'caller_fn', 'println!'],
        ['collect_all', 'call', 'caller_fn', 'collect_all::<i32>(5)'],
        ['delta', 'call', 'caller_fn', 'delta(epsilon(6))'],
        ['epsilon', 'call', 'caller_fn', 'delta(epsilon(6))'],
        ['gamma', 'member', 'run', 'self.gamma(7)']]],
    csharp: ['csharp.cs', [
        ['Alpha', 'call', 'Run', 'Alpha(1)'],
        ['Beta', 'member', 'Run', 'obj.Beta(2)'],
        ['Gamma', 'new', 'Run', 'new Gamma(3)'],
        ['List', 'new', 'Run', 'new List<int>()'],
        ['Convert', 'call', 'Run', 'Convert<int>(4)'],
        ['Delta', 'call', 'Run', 'Delta(Epsilon(5))'],
        ['Epsilon', 'call', 'Run', 'Delta(Epsilon(5))']]],
    ruby: ['ruby.rb', [
        ['alpha', 'call', 'caller_fn', 'alpha(1)'],
        ['beta', 'member', 'caller_fn', 'obj.beta(2)'],
        ['Gamma', 'new', 'caller_fn', 'Gamma.new(3)'],
        ['delta', 'call', 'caller_fn', 'delta(epsilon(4))'],
        ['epsilon', 'call', 'caller_fn', 'delta(epsilon(4))'],
        ['gamma', 'call', 'run', 'gamma(5)'],
        ['zeta', 'call', null, 'zeta(6)']]],
    bash: ['bash.sh', [
        ['alpha', 'command', 'caller_fn', 'alpha 1'],
        ['ls', 'command', 'caller_fn', 'ls -l'],
        ['grep', 'command', 'caller_fn', 'grep x'],
        ['zeta', 'command', null, 'zeta 2']]],
    kotlin: ['kotlin.kt', [
        ['alpha', 'call', 'callerFn', 'alpha(1)'],
        ['beta', 'member', 'callerFn', 'obj.beta(2)'],
        ['Gamma', 'call', 'callerFn', 'Gamma(3)'],
        ['delta', 'call', 'callerFn', 'delta(epsilon(4))'],
        ['epsilon', 'call', 'callerFn', 'delta(epsilon(4))'],
        ['gamma', 'call', 'run', 'gamma(5)']]],
    swift: ['swift.swift', [
        ['alpha', 'call', 'callerFn', 'alpha(1)'],
        ['beta', 'member', 'callerFn', 'obj.beta(2)'],
        ['Gamma', 'call', 'callerFn', 'Gamma(x: 3)'],
        ['delta', 'call', 'callerFn', 'delta(epsilon(4))'],
        ['epsilon', 'call', 'callerFn', 'delta(epsilon(4))'],
        ['gamma', 'call', 'run', 'gamma(5)']]],
    php: ['php.php', [
        ['alpha', 'call', 'caller_fn', 'alpha(1)'],
        ['beta', 'member', 'caller_fn', '$obj->beta(2)'],
        ['beta2', 'member', 'caller_fn', 'beta2(3)'],
        ['create', 'member', 'caller_fn', 'Gamma::create(4)'],
        ['Gamma', 'new', 'caller_fn', 'new Gamma(5)'],
        ['bar', 'call', 'caller_fn', '\\Foo\\bar(6)'],
        ['delta', 'call', 'caller_fn', 'delta(epsilon(7))'],
        ['epsilon', 'call', 'caller_fn', 'delta(epsilon(7))'],
        ['gamma', 'member', 'run', '$this->gamma(8)'],
        ['zeta', 'call', null, 'zeta(9)']]],
    lua: ['lua.lua', [
        ['alpha', 'call', 'caller_fn', 'alpha(1)'],
        ['beta', 'member', 'caller_fn', 'obj.beta(2)'],
        ['gamma', 'member', 'caller_fn', 'obj:gamma(3)'],
        ['delta', 'call', 'caller_fn', 'delta(epsilon(4))'],
        ['epsilon', 'call', 'caller_fn', 'delta(epsilon(4))'],
        ['inner', 'call', 'helper', 'inner(5)'],
        ['zeta', 'call', null, 'zeta(6)']]],
    dart: ['dart.dart', [
        ['alpha', 'call', 'callerFn', 'alpha(1)'],
        ['beta', 'member', 'callerFn', 'obj.beta(2)'],
        ['Gamma', 'call', 'callerFn', 'Gamma(3)'],
        ['delta', 'call', 'callerFn', 'delta(epsilon(4))'],
        ['epsilon', 'call', 'callerFn', 'delta(epsilon(4))'],
        ['gamma', 'call', 'run', 'gamma(5)']]],
    scala: ['scala.scala', [
        ['alpha', 'call', 'callerFn', 'alpha(1)'],
        ['beta', 'member', 'callerFn', 'obj.beta(2)'],
        ['Gamma', 'new', 'callerFn', 'new Gamma(3)'],
        ['delta', 'call', 'callerFn', 'delta(epsilon(4))'],
        ['epsilon', 'call', 'callerFn', 'delta(epsilon(4))']]],
    haskell: ['haskell.hs', [
        ['alpha', 'call', 'callerFn', 'alpha x'],
        ['delta', 'call', 'callerFn', 'delta (epsilon 4)'],
        ['epsilon', 'call', 'callerFn', 'delta (epsilon 4)'],
        ['lookup', 'member', 'other', 'Map.lookup']]],
    ocaml: ['ocaml.ml', [
        ['alpha', 'call', 'caller_fn', 'alpha 1'],
        ['iter', 'member', 'caller_fn', 'List.iter'],
        ['delta', 'call', 'caller_fn', 'delta (epsilon 4)'],
        ['epsilon', 'call', 'caller_fn', 'delta (epsilon 4)'],
        /* `let () = ...` binds no name */
        ['zeta', 'call', '(anonymous)', 'zeta 5']]]
};

function lineOf(src, text) {
    var lines = src.split('\n');
    for (var i = 0; i < lines.length; i++)
        if (lines[i].indexOf(text) >= 0) return i + 1;
    return -1;
}

/* Every expected reference present with the right kind, caller and line,
 * and nothing else reported. */
function assertRefs(lang) {
    var file = expected_refs[lang][0], want = expected_refs[lang][1];
    var src = readSample('refs/' + file);
    var r = ts.extractReferences(src, lang);
    var ok = !r.hasErrors && r.references.length === want.length;
    if (r.hasErrors) printf("\n  [unexpected hasErrors=true]");
    if (r.references.length !== want.length)
        printf("\n  [count: got %d, expected %d: %J]", r.references.length, want.length,
               r.references.map(function(x){ return x.kind + ':' + x.name + '<' + x.caller + '>@' + x.line; }));
    want.forEach(function(w) {
        var line = lineOf(src, w[3]);
        var hit = r.references.some(function(x) {
            return x.name === w[0] && x.kind === w[1] && x.caller === w[2] && x.line === line;
        });
        if (!hit || line < 0) { printf("\n  [missing: %J at line %d]", w, line); ok = false; }
    });
    if (!ok) printf("\n");
    return ok;
}

testFeature("extractReferences: referenceLanguages covers every fixture", function() {
    var langs = Object.keys(expected_refs);
    return ts.referenceLanguages.length === langs.length
        && langs.every(function(l){ return ts.referenceLanguages.indexOf(l) >= 0; });
});

Object.keys(expected_refs).forEach(function(lang) {
    testFeature("extractReferences: " + lang + " (" + expected_refs[lang][1].length + " refs)",
                function() { return assertRefs(lang); });
});

testFeature("extractReferences: context, callerKind, callerLine", function() {
    var src = readSample('refs/javascript.js');
    var r = ts.extractReferences(src, 'javascript', {name: 'beta'});
    var x = r.references[0];
    return r.references.length === 1 && x.context === 'obj.beta(2);'
        && x.callerKind === 'function_declaration'
        && x.callerLine === lineOf(src, 'function caller_fn') && x.column === 9;
});

testFeature("extractReferences: name filter and limit", function() {
    var src = readSample('refs/c.c');
    var byName = ts.extractReferences(src, 'c', {name: 'fp'});
    var lim = ts.extractReferences(src, 'c', {limit: 2});
    return byName.references.length === 2 && byName.truncated === false
        && lim.references.length === 2 && lim.truncated === true;
});

testFeature("extractReferences: throws for languages without patterns", function() {
    try { ts.extractReferences('a{}', 'css'); return false; }
    catch (e) { return /no built-in reference patterns/.test(e.message); }
});

/* ========== C/C++ declarator names ========== */

testFeature("cpp: in-class method, operator and destructor names", function() {
    var s = 'struct S {\n  float dist(const char *code) { return 0; }\n' +
            '  float operator()(int i) { return 1; }\n  ~S() {}\n};\n';
    var got = ts.extractSymbols(s, 'cpp').symbols.map(function(x){ return x.name; });
    return JSON.stringify(got) === '["S","dist","operator()","~S"]';
});

testFeature("c: struct uses are not symbols; typedefs named by declarator", function() {
    var s = 'struct tm *conv(struct tm *t);\n' +
            'typedef struct {\n    struct tm spring;\n} rp_seasons;\n';
    var got = ts.extractSymbols(s, 'c').symbols.map(function(x){ return x.kind + ':' + x.name; });
    return JSON.stringify(got) ===
        '["function_declaration:conv","type_definition:rp_seasons","struct_specifier:(anonymous)"]';
});

testFeature("cpp: local `Type var(args);` is not a prototype", function() {
    var s = 'void f() { Clustering clus(d, nlist, cp); }\nint proto(int a);\n';
    var got = ts.extractSymbols(s, 'cpp').symbols.map(function(x){ return x.kind + ':' + x.name; });
    return JSON.stringify(got) === '["function_definition:f","function_declaration:proto"]';
});

testFeature("ocaml: a let is named by its pattern, not its body", function() {
    var got = ts.extractSymbols('let () = zeta 5\nlet add x y = plus x y\n', 'ocaml')
        .symbols.map(function(x){ return x.name; });
    return JSON.stringify(got) === '["(anonymous)","add"]';
});

testFeature("javascript/typescript: functions in variables, properties, assignments", function() {
    var s = 'export const f = (a) => { g(); };\nvar o = { m: function () { h(); }, n: 1 };\n' +
            'exports.k = function () { j(); };\nconst v = 5;\n';
    var syms = ts.extractSymbols(s, 'typescript').symbols.map(function(x){ return x.kind + ':' + x.name; });
    var refs = ts.extractReferences(s, 'typescript').references.map(function(x){ return x.name + '<' + x.caller + '>'; });
    return JSON.stringify(syms) === '["arrow_function:f","function_expression:m","function_expression:k"]' &&
           JSON.stringify(refs) === '["g<f>","h<m>","j<k>"]';
});

testFeature("javascript: a bound function encloses only its own body", function() {
    var s = 'req(1).f = function () { a(); };\nvar g = (function () { b(); });\n';
    var refs = ts.extractReferences(s, 'javascript').references.map(function(x){ return x.name + '<' + x.caller + '>'; });
    return JSON.stringify(refs) === '["req<null>","a<f>","b<g>"]';
});

testFeature("typescript: a wrapped function is named by its variable, inside a function by the function", function() {
    var s = 'const conn = Effect.fn("x")(function* (t) { yield withTimeout(t); });\n' +
            'function outer() { const local = make(); }\n';
    var refs = ts.extractReferences(s, 'typescript').references.map(function(x){ return x.name + '<' + x.caller + '>'; });
    return JSON.stringify(refs) === '["fn<conn>","withTimeout<conn>","make<outer>"]';
});

testFeature("javascript: an options object passed to a call defines nothing", function() {
    var s = 'const conn = run({ try: () => go(), catch: (e) => e });\nvar o = { m: function () { h(); } };\n';
    var syms = ts.extractSymbols(s, 'javascript').symbols.map(function(x){ return x.name; });
    var refs = ts.extractReferences(s, 'javascript').references.map(function(x){ return x.name + '<' + x.caller + '>'; });
    return JSON.stringify(syms) === '["m"]' &&
           JSON.stringify(refs) === '["run<conn>","go<conn>","h<m>"]';
});

testFeature("javascript: generator declarations are symbols", function() {
    var got = ts.extractSymbols('function* g() { yield 1; }', 'javascript').symbols;
    return got.length === 1 && got[0].name === 'g'
        && got[0].kind === 'generator_function_declaration';
});

testFeature.exit();
