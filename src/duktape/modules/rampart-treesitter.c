/* Copyright (C) 2026  Aaron Flin - All Rights Reserved
 * You may use, distribute or alter this code under the
 * terms of the MIT license
 * see https://opensource.org/licenses/MIT
 *
 * rampart-treesitter: JS-facing tree-sitter binding.
 *
 * v1 surface — JavaScript only, proving the build wiring and shape:
 *   var ts = require('rampart-treesitter');
 *   ts.languages                     -> ['javascript']
 *   ts.extractSymbols(src, lang)     -> {symbols:[...], hasErrors, extract()}
 *      each symbol: {name, kind, line, column, signature, startByte, endByte}
 *   ts.query(src, lang, pattern)     -> {matches:[{pattern, captures}], ...}
 *   ts.extractReferences(src, lang)  -> {references:[{name, kind, caller, ...}]}
 *   ts.grammarInfo(lang)             -> {nodeTypes, fields}
 *
 * Source extraction: extractSymbols retains a reference to `src` (a
 * hidden-symbol property on the result — duktape strings are
 * refcounted+interned, so this is a reference, not a copy), enabling
 * on-demand slicing without re-reading:
 *   result.extract(199)              -> src bytes [startByte,endByte) of symbol 199
 *   result.extract('toISOString')    -> same, for the first symbol so named
 * The slice is byte-exact by construction: it indexes the very buffer
 * tree-sitter parsed, so there is no UTF-8/CESU-8 offset drift and no
 * dependence on the file still existing or being unchanged on disk.
 *
 * Symbol-resolution model: the main rampart binary already links the
 * tree-sitter runtime and the JS grammar (for the transpiler). This
 * module declares those functions `extern` and they resolve from the
 * main process at dlopen time — exactly the pattern rampart-totext.c
 * uses for libdeflate. The .so itself contains only this file's code,
 * keeping it small and avoiding duplicate runtime objects.
 *
 * Adding a language later means: vendor the grammar's parser.c/scanner.c
 * under extern/tree-sitter/tree-sitter-<lang>/ (mirroring how the JS
 * grammar lives at extern/tree-sitter/tree-sitter-javascript/), wire
 * its parser.c (and scanner.c if present) into the rampart binary's
 * add_executable so the main process owns the tree_sitter_<lang>()
 * symbol, then add a row to LANGUAGES[] below. No changes to the .so
 * link list — symbols resolve at load time.
 */

#include "rampart.h"

/* this module's version; bump it when the module changes (see rampart.h) */
RP_MODULE_VERSION("0.8.0");
#include <tree_sitter/api.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <regex.h>
#include <pthread.h>

/* Grammar entry points. `tree_sitter_javascript` lives in the main
 * rampart binary (transpiler uses it) and resolves at dlopen. The rest
 * are statically linked into this .so via the CMake source list. */
extern const TSLanguage *tree_sitter_javascript(void);
extern const TSLanguage *tree_sitter_c(void);
extern const TSLanguage *tree_sitter_python(void);
extern const TSLanguage *tree_sitter_java(void);
extern const TSLanguage *tree_sitter_cpp(void);
extern const TSLanguage *tree_sitter_go(void);
extern const TSLanguage *tree_sitter_rust(void);
extern const TSLanguage *tree_sitter_typescript(void);
extern const TSLanguage *tree_sitter_tsx(void);
extern const TSLanguage *tree_sitter_c_sharp(void);
extern const TSLanguage *tree_sitter_ruby(void);
extern const TSLanguage *tree_sitter_bash(void);
extern const TSLanguage *tree_sitter_kotlin(void);
extern const TSLanguage *tree_sitter_php_only(void);
extern const TSLanguage *tree_sitter_swift(void);
extern const TSLanguage *tree_sitter_lua(void);
extern const TSLanguage *tree_sitter_dart(void);
extern const TSLanguage *tree_sitter_scala(void);
extern const TSLanguage *tree_sitter_haskell(void);
extern const TSLanguage *tree_sitter_ocaml(void);
/* Elixir grammar is bundled but not surfaced via extractSymbols. Its
 * grammar deliberately parses `def foo` / `defmodule Foo` as generic
 * `call` nodes (because in Elixir those ARE function calls, evaluated
 * as macros). Extracting symbols requires walking call nodes and
 * filtering by the callee name — per-language logic that doesn't fit
 * the current LANGUAGES[]-table dispatch. Available for a future
 * parse() API or a dedicated elixir helper. */
extern const TSLanguage *tree_sitter_elixir(void);
/* Markup / config grammars — linked but not currently surfaced via
 * extractSymbols. The symbols remain present for a future parse() API
 * or other callers that want to do their own AST walks. */
extern const TSLanguage *tree_sitter_css(void);
extern const TSLanguage *tree_sitter_toml(void);
extern const TSLanguage *tree_sitter_yaml(void);
extern const TSLanguage *tree_sitter_markdown(void);
extern const TSLanguage *tree_sitter_markdown_inline(void);

/* Per-language dispatch table.
 *   fn_node_types       — NULL-terminated array of tree-sitter node-type
 *                         names that represent the "top-level definitions"
 *                         extractSymbols should surface.
 *   name_field          — tree-sitter field name carrying the symbol's
 *                         identifier (works for JS-style "name=X" grammars).
 *   fallback_name_types — NULL-terminated list of node types to scan for
 *                         as a fallback when field lookup misses. Used for
 *                         grammars (like C) where the identifier is buried
 *                         inside a declarator chain; we descend depth-first
 *                         and pick the first matching descendant. */
typedef struct {
    const char  *name;
    const TSLanguage *(*get_language)(void);
    const char  *fn_node_types[12];       /* NULL-terminated */
    const char  *name_field;              /* NULL → skip field lookup */
    const char  *fallback_name_types[12]; /* NULL-terminated */
} lang_def_t;

static const lang_def_t LANGUAGES[] = {
    {
        "javascript",
        tree_sitter_javascript,
        { "function_declaration", "generator_function_declaration",
          "class_declaration", "method_definition", NULL },
        "name",
        { NULL }
    },
    {
        "c",
        tree_sitter_c,
        /* preproc_def covers `#define X value`; preproc_function_def
         * covers `#define FOO(x) ...`. Both have an identifier as their
         * first named child (the macro name). They get treated as
         * symbols so list_project_symbols / recall_project_def can find
         * macros without a separate code path. */
        { "function_definition", "struct_specifier", "enum_specifier",
          "union_specifier", "type_definition",
          "preproc_def", "preproc_function_def", NULL },
        "name",
        /* C function_definition has no "name" field; the identifier is
         * buried inside the declarator. First identifier or type_identifier
         * descendant in source order is what we want. */
        { "identifier", "type_identifier", NULL }
    },
    {
        "cpp",
        tree_sitter_cpp,
        /* C++ shares C's function_definition structure but adds class,
         * namespace, and template declarations. Skipping template_declaration
         * here — its body is a class/function we want to capture at the
         * inner level so we don't double-emit.
         * preproc_def / preproc_function_def included for symmetry with
         * the C grammar — both capture macro names. */
        { "function_definition", "class_specifier", "struct_specifier",
          "enum_specifier", "union_specifier", "namespace_definition",
          "type_definition",
          "preproc_def", "preproc_function_def", NULL },
        "name",
        /* Only "identifier" in the fallback list — NOT type_identifier.
         * C++ template functions like `T identity(T)` have the return
         * type's type_identifier appear before the function's identifier
         * in source order; including type_identifier here would make
         * depth-first match pick the return type name as the function
         * name. With identifier-only, qualified-name functions like
         * `int ns::Foo::bar()` still resolve correctly because
         * namespace_identifier is a distinct node type. */
        { "identifier", NULL }
    },
    {
        "python",
        tree_sitter_python,
        /* function_definition and class_definition cover top-level defs
         * AND decorated ones — the recursive walk picks them up inside
         * decorated_definition wrappers, so no need to list that. */
        { "function_definition", "class_definition", NULL },
        "name",
        { NULL }
    },
    {
        "java",
        tree_sitter_java,
        { "method_declaration", "constructor_declaration",
          "class_declaration", "interface_declaration",
          "enum_declaration", "annotation_type_declaration",
          "record_declaration", NULL },
        "name",
        { NULL }
    },
    {
        "go",
        tree_sitter_go,
        /* type_spec sits inside type_declaration and is where the actual
         * named type lives — emitting it directly avoids the wrapper
         * having no useful name field. */
        { "function_declaration", "method_declaration", "type_spec", NULL },
        "name",
        { NULL }
    },
    {
        "rust",
        tree_sitter_rust,
        /* impl_item has no `name` field — its identity is "impl <Type>"
         * or "impl <Trait> for <Type>". Skipping it for v1; the methods
         * inside (function_item) are picked up by the recursive walk. */
        { "function_item", "struct_item", "enum_item", "trait_item",
          "type_item", "mod_item", "const_item", "static_item",
          "macro_definition", NULL },
        "name",
        { NULL }
    },
    {
        "typescript",
        tree_sitter_typescript,
        { "function_declaration", "generator_function_declaration",
          "class_declaration", "method_definition",
          "abstract_class_declaration", "abstract_method_signature",
          "interface_declaration", "type_alias_declaration",
          "enum_declaration", NULL },
        "name",
        { NULL }
    },
    {
        "tsx",
        tree_sitter_tsx,
        /* TSX is a superset of TypeScript syntax for files that include
         * JSX expressions; its symbol-extraction shape is identical. */
        { "function_declaration", "generator_function_declaration",
          "class_declaration", "method_definition",
          "abstract_class_declaration", "abstract_method_signature",
          "interface_declaration", "type_alias_declaration",
          "enum_declaration", NULL },
        "name",
        { NULL }
    },
    {
        /* tree-sitter calls the grammar "c_sharp" (underscore) — keep
         * the JS-facing name "csharp" to match what users will type. */
        "csharp",
        tree_sitter_c_sharp,
        { "method_declaration", "constructor_declaration",
          "class_declaration", "struct_declaration",
          "interface_declaration", "enum_declaration",
          "record_declaration", "delegate_declaration",
          "namespace_declaration", "property_declaration", NULL },
        "name",
        { NULL }
    },
    {
        "ruby",
        tree_sitter_ruby,
        /* Ruby's method/class structure. `singleton_method` is the
         * "def self.foo" form. */
        { "method", "singleton_method", "class", "module", NULL },
        "name",
        { NULL }
    },
    {
        "bash",
        tree_sitter_bash,
        /* Bash function definitions: `foo() { ... }` and `function foo
         * { ... }` — both parse to function_definition. */
        { "function_definition", NULL },
        "name",
        { NULL }
    },
    {
        "kotlin",
        tree_sitter_kotlin,
        { "function_declaration", "class_declaration",
          "object_declaration", "property_declaration",
          "type_alias", NULL },
        "simple_identifier",  /* kotlin grammar uses simple_identifier instead of plain "name" */
        { "simple_identifier", "type_identifier", NULL }
    },
    {
        /* PHP grammar function is tree_sitter_php_only (we vendored the
         * php_only variant, which assumes pure-PHP files). Surface name
         * "php" for ergonomic ts.extractSymbols(src, 'php'). */
        "php",
        tree_sitter_php_only,
        { "function_definition", "method_declaration",
          "class_declaration", "interface_declaration",
          "trait_declaration", "enum_declaration",
          "namespace_definition", NULL },
        "name",
        { NULL }
    },
    {
        "swift",
        tree_sitter_swift,
        /* Swift uses class_declaration/protocol_declaration etc. The
         * declaration node has a "name" field carrying a simple_identifier
         * or type_identifier in most cases. */
        { "function_declaration", "class_declaration",
          "protocol_declaration", "deinit_declaration",
          "init_declaration", "subscript_declaration",
          "typealias_declaration", "associatedtype_declaration",
          "property_declaration", "enum_declaration",
          "enum_entry", NULL },
        "name",
        { "simple_identifier", "type_identifier", NULL }
    },
    {
        "lua",
        tree_sitter_lua,
        /* Lua doesn't have classes natively; functions and tables are
         * the primary structure. function_declaration covers `function
         * foo()` and `function M.foo()` at top level; local_function
         * for `local function foo()`. */
        { "function_declaration", "local_function", "function_definition_statement", NULL },
        "name",
        { NULL }
    },
    {
        "dart",
        tree_sitter_dart,
        /* Dart top-level + class member defs. We use function_signature
         * (NOT method_signature) — method_signature wraps function_signature
         * in the AST for class methods, so matching both would emit
         * the same symbol twice. function_signature alone catches
         * both top-level functions and class methods. constructor /
         * getter / setter / factory have their own *_signature nodes
         * for distinct shapes. */
        { "class_definition", "mixin_declaration", "enum_declaration",
          "extension_declaration", "function_signature",
          "getter_signature", "setter_signature", "constructor_signature",
          "factory_constructor_signature", NULL },
        "name",
        { "identifier", NULL }
    },
    {
        "scala",
        tree_sitter_scala,
        /* Scala 3 + Scala 2 features. function_declaration is abstract,
         * function_definition has a body. object_definition covers
         * Scala's singletons. */
        { "function_declaration", "function_definition",
          "class_definition", "object_definition", "trait_definition",
          "enum_definition", "given_definition", "type_definition",
          "val_definition", "val_declaration", NULL },
        "name",
        { NULL }
    },
    {
        "haskell",
        tree_sitter_haskell,
        /* Haskell top-level defs use unusual node names: `function`
         * for `foo x = ...`, `signature` for `foo :: Int -> Int`,
         * `data_type` / `newtype` / `type_synonym` for type decls,
         * `class` / `instance` for typeclass stuff.
         *
         * QUIRK: tree-sitter-haskell uses the SAME `function` node
         * type for function DEFINITIONS and for function-TYPE
         * expressions inside signatures (e.g. `Int -> Int`). The
         * walker can't distinguish them, so type sigs introduce
         * phantom function rows with names like 'Int' or 'a'. Locked
         * in tests; agent users see them as noise but they're
         * mostly harmless. */
        { "function", "signature", "data_type", "newtype",
          "type_synonym", "class", "instance", "module", NULL },
        "name",
        /* haskell grammar uses 'variable' for function names, not plain
         * identifier. type_identifier-ish for types. */
        { "variable", "name", "constructor", "module_id", NULL }
    },
    {
        "ocaml",
        tree_sitter_ocaml,
        /* OCaml top-level: value_definition for `let foo = ...`,
         * type_binding for type defs, module_binding for modules,
         * exception_definition for exceptions (where the name is a
         * constructor_name since exceptions are constructors). */
        { "value_definition", "type_binding", "module_binding",
          "exception_definition", "class_binding", "class_definition",
          "external", "method_definition", NULL },
        "name",
        { "value_name", "type_constructor", "module_name",
          "value_pattern", "constructor_name", NULL }
    },
    {
        /* CSS is not a traditional programming language but has real
         * "definitions": named rules (rule_set with class/id/tag
         * selectors), @keyframes (named), @font-face. tree-sitter-css
         * uses positional children for rule_set's selectors (no `name`
         * field), so we lean on the fallback walker: the first
         * selector descendant becomes the symbol's name. For
         * `.button { ... }` the name is `.button`; for `#main` it's
         * `#main`; for `h1, h2 { ... }` it's the first selector found
         * (h1). For @keyframes the `name` field works directly. */
        "css",
        tree_sitter_css,
        { "rule_set", "keyframes_statement",
          "font_face_statement", "media_statement", NULL },
        "name",
        { "class_selector", "id_selector", "tag_name",
          "attribute_selector", "pseudo_class_selector",
          "pseudo_element_selector", "nesting_selector",
          "keyframes_name", NULL }
    },
    /* Below: grammars bundled in the module for parse() but NOT
     * exposed via extractSymbols. fn_node_types[0]==NULL is the
     * marker — extractSymbols throws "bundled but not exposed", parse
     * works normally. ts.languages filters these out; ts.parseLanguages
     * lists them. */
    { "yaml",            tree_sitter_yaml,            { NULL }, NULL, { NULL } },
    { "toml",            tree_sitter_toml,            { NULL }, NULL, { NULL } },
    { "markdown",        tree_sitter_markdown,        { NULL }, NULL, { NULL } },
    { "markdown_inline", tree_sitter_markdown_inline, { NULL }, NULL, { NULL } },
    { "elixir",          tree_sitter_elixir,          { NULL }, NULL, { NULL } },
    { NULL, NULL, { NULL }, NULL, { NULL } }
};

static const lang_def_t *find_language(const char *name)
{
    for (int i = 0; LANGUAGES[i].name; i++) {
        if (strcmp(LANGUAGES[i].name, name) == 0) return &LANGUAGES[i];
    }
    return NULL;
}

/* Match `type` against the language's known function-like node types. */
static int is_fn_node(const lang_def_t *lang, const char *type)
{
    for (int i = 0; lang->fn_node_types[i]; i++) {
        if (strcmp(lang->fn_node_types[i], type) == 0) return 1;
    }
    return 0;
}

/* Depth-first search under `node` for the first descendant whose type is
 * in the language's fallback_name_types list. Returns (TSNode){0} if
 * nothing matches. Used when ts_node_child_by_field_name comes up empty
 * — typical for C function_definitions where the identifier is several
 * levels deep inside a declarator chain. */
static TSNode find_fallback_name(const lang_def_t *lang, TSNode node)
{
    if (!lang->fallback_name_types[0]) return (TSNode){0};
    const char *type = ts_node_type(node);
    for (int i = 0; lang->fallback_name_types[i]; i++) {
        if (strcmp(type, lang->fallback_name_types[i]) == 0) return node;
    }
    uint32_t n = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < n; i++) {
        TSNode hit = find_fallback_name(lang, ts_node_named_child(node, i));
        if (!ts_node_is_null(hit)) return hit;
    }
    return (TSNode){0};
}

/* Push a string copy of the source range covered by `node` onto the
 * duktape stack. Caller owns the stack slot. */
static void push_node_text(duk_context *ctx, const char *src, TSNode node)
{
    uint32_t start = ts_node_start_byte(node);
    uint32_t end   = ts_node_end_byte(node);
    duk_push_lstring(ctx, src + start, (duk_size_t)(end - start));
}

/* Cap a node's source range when pushed — used for `signature`, where
 * we don't want the whole function body inlined into the result. We
 * take up to `max` bytes from the start of the node and append "..."
 * if there was more. */
#define SIGNATURE_MAX 256

static void push_signature(duk_context *ctx, const char *src, TSNode node)
{
    uint32_t start = ts_node_start_byte(node);
    uint32_t end   = ts_node_end_byte(node);
    uint32_t len   = end - start;
    if (len <= SIGNATURE_MAX) {
        duk_push_lstring(ctx, src + start, (duk_size_t)len);
        return;
    }
    /* Truncate at first '{' if there is one before the cap — for
     * function bodies, that's a natural break between signature and
     * implementation. Otherwise hard-cap at SIGNATURE_MAX. */
    uint32_t cut = SIGNATURE_MAX;
    for (uint32_t i = start; i < start + SIGNATURE_MAX && i < end; i++) {
        if (src[i] == '{') { cut = i - start; break; }
    }
    duk_push_lstring(ctx, src + start, (duk_size_t)cut);
    duk_push_string(ctx, "...");
    duk_concat(ctx, 2);
}

/* True for C and C++ — those grammars share a function_definition shape
 * where the identifier is buried inside a function_declarator subtree
 * via the `declarator` field, AND prototypes appear as `declaration`
 * nodes (free-function decls in headers) or `field_declaration` (class
 * member decls inside a class body). Both cases need treatment that
 * other tree-sitter grammars don't. */
static int is_c_family(const lang_def_t *lang)
{
    return lang && lang->name &&
        (strcmp(lang->name, "c") == 0 || strcmp(lang->name, "cpp") == 0);
}

/* For a C/C++ `declaration` node, determine whether its declarator is
 * a function_declarator (i.e., this is a function prototype, not a
 * variable / type / extern declaration). Returns the function_declarator
 * subtree on match, else (TSNode){0}. */
static TSNode c_proto_declarator(TSNode decl)
{
    TSNode d = ts_node_child_by_field_name(decl, "declarator", 10);
    if (ts_node_is_null(d)) return (TSNode){0};
    /* Walk down through pointer_declarator wrappers (for return-type
     * pointers like `char *foo();`). The innermost declarator is the
     * function_declarator if this is a prototype. */
    while (!ts_node_is_null(d) &&
           strcmp(ts_node_type(d), "pointer_declarator") == 0) {
        TSNode inner = ts_node_child_by_field_name(d, "declarator", 10);
        if (ts_node_is_null(inner)) break;
        d = inner;
    }
    if (!ts_node_is_null(d) &&
        strcmp(ts_node_type(d), "function_declarator") == 0)
        return d;
    return (TSNode){0};
}

/* Follow a C/C++ declarator chain to the declared name: identifier,
 * field_identifier (in-class method), operator_name or destructor_name.
 * The first identifier in source order can be a parameter instead. */
static TSNode c_declarator_name(TSNode d)
{
    for (int depth = 0; depth < 32 && !ts_node_is_null(d); depth++) {
        const char *t = ts_node_type(d);
        if (!strcmp(t, "identifier") || !strcmp(t, "field_identifier") ||
            !strcmp(t, "operator_name") || !strcmp(t, "destructor_name") ||
            !strcmp(t, "type_identifier"))
            return d;
        TSNode n;
        if (!strcmp(t, "qualified_identifier") || !strcmp(t, "template_function") ||
            !strcmp(t, "template_type"))
            n = ts_node_child_by_field_name(d, "name", 4);
        else {
            n = ts_node_child_by_field_name(d, "declarator", 10);
            /* reference_declarator & co. carry the inner declarator unnamed */
            if (ts_node_is_null(n) && ts_node_named_child_count(d))
                n = ts_node_named_child(d, 0);
        }
        d = n;
    }
    return (TSNode){0};
}

/* Visit `node`. If it's a definition we care about, push one object
 * onto the array at `arr_idx`. Then recurse into children — class
 * bodies contain method_definitions which we want to surface.
 *
 * C/C++ special cases:
 *   - function_definition: the identifier lives inside the
 *     `declarator` subtree, NOT at the top of the node. Restricting
 *     the fallback search to that subtree avoids picking the return
 *     type (a type_identifier for typedef returns like `duk_ret_t fn`)
 *     as the function name.
 *   - declaration: if the declarator is a function_declarator, this is
 *     a function prototype (typical of headers). Emit it with
 *     kind="function_declaration" so callers can filter; the name
 *     extraction uses the same declarator-subtree narrowing.
 */
static int is_js_family(const lang_def_t *lang)
{
    return !strcmp(lang->name, "javascript") || !strcmp(lang->name, "typescript") ||
           !strcmp(lang->name, "tsx");
}

/* The function a JS binding holds, looking through parentheses, or null. */
static TSNode js_fn_value(TSNode v)
{
    while (!ts_node_is_null(v) && !strcmp(ts_node_type(v), "parenthesized_expression") &&
           ts_node_named_child_count(v) == 1)
        v = ts_node_named_child(v, 0);
    if (ts_node_is_null(v)) return v;
    const char *t = ts_node_type(v);
    if (!strcmp(t, "arrow_function") || !strcmp(t, "function_expression") ||
        !strcmp(t, "generator_function"))
        return v;
    return (TSNode){0};
}

/* A property of an object passed straight to a call -- an options bag like
 * f({ try: () => ... }) -- names no definition of its own. */
static int js_pair_in_call_args(TSNode pair)
{
    TSNode obj = ts_node_parent(pair);
    if (ts_node_is_null(obj) || strcmp(ts_node_type(obj), "object")) return 0;
    TSNode up = ts_node_parent(obj);
    return !ts_node_is_null(up) && !strcmp(ts_node_type(up), "arguments");
}

/* For a JS binding symbol (`const f = () => {}` and the like), the
 * function node itself; null for other symbols. */
static TSNode js_binding_fn(const lang_def_t *lang, TSNode node)
{
    const char *t = ts_node_type(node);
    if (!is_js_family(lang)) return (TSNode){0};
    if (!strcmp(t, "variable_declarator") || (!strcmp(t, "pair") && !js_pair_in_call_args(node)))
        return js_fn_value(ts_node_child_by_field_name(node, "value", 5));
    if (!strcmp(t, "assignment_expression"))
        return js_fn_value(ts_node_child_by_field_name(node, "right", 5));
    return (TSNode){0};
}

/* If `node` is a symbol extractSymbols would emit, set *name_node (may be
 * null) and *kind, and return 1. Shared by walk_collect and the
 * enclosing-symbol lookup in extractReferences. */
static int symbol_info(const lang_def_t *lang, TSNode node,
                       TSNode *name_node, const char **kind)
{
    const char *type = ts_node_type(node);
    int emit       = is_fn_node(lang, type);
    TSNode subject = node;     /* node-wide name search by default */

    *kind = type;
    *name_node = (TSNode){0};

    if (is_c_family(lang)) {
        int spec = !strcmp(type, "struct_specifier") || !strcmp(type, "union_specifier") ||
                   !strcmp(type, "enum_specifier") || !strcmp(type, "class_specifier");
        /* `struct tm *t` uses a type; only a body defines one */
        if (emit && spec && ts_node_is_null(ts_node_child_by_field_name(node, "body", 4)))
            return 0;
        /* name from the node itself, never from a member inside the body */
        if (emit && spec) {
            *name_node = ts_node_child_by_field_name(node, "name", 4);
            if (!ts_node_is_null(*name_node))
                *name_node = c_declarator_name(*name_node);
            return 1;
        }
        if (emit && !strcmp(type, "type_definition")) {
            *name_node = c_declarator_name(ts_node_child_by_field_name(node, "declarator", 10));
            return 1;
        }
        if (strcmp(type, "function_definition") == 0) {
            TSNode d = ts_node_child_by_field_name(node, "declarator", 10);
            if (!ts_node_is_null(d)) {
                *name_node = c_declarator_name(d);
                if (!ts_node_is_null(*name_node)) return 1;
                subject = d;    /* keep return types out of the fallback */
            }
        } else if (!emit && strcmp(type, "declaration") == 0) {
            /* A prototype -- but not inside a block, where C++ parses
             * `Type var(args);` as one (the "most vexing parse"). */
            TSNode par = ts_node_parent(node);
            TSNode d = c_proto_declarator(node);
            if (!ts_node_is_null(d) && !(!ts_node_is_null(par) &&
                    !strcmp(ts_node_type(par), "compound_statement"))) {
                *kind = "function_declaration";
                *name_node = c_declarator_name(d);
                if (!ts_node_is_null(*name_node)) return 1;
                emit    = 1;
                subject = d;
            }
        }
    }
    /* JS/TS functions held in a binding: `const f = () => {}`,
     * `{ f: function () {} }`, `exports.f = function () {}`. */
    if (!emit && is_js_family(lang)) {
        TSNode v = (TSNode){0}, nm = (TSNode){0};
        if (!strcmp(type, "variable_declarator")) {
            v = ts_node_child_by_field_name(node, "value", 5);
            nm = ts_node_child_by_field_name(node, "name", 4);
        } else if (!strcmp(type, "pair") && !js_pair_in_call_args(node)) {
            v = ts_node_child_by_field_name(node, "value", 5);
            nm = ts_node_child_by_field_name(node, "key", 3);
        } else if (!strcmp(type, "assignment_expression")) {
            v = ts_node_child_by_field_name(node, "right", 5);
            nm = ts_node_child_by_field_name(node, "left", 4);
            if (!ts_node_is_null(nm) && !strcmp(ts_node_type(nm), "member_expression"))
                nm = ts_node_child_by_field_name(nm, "property", 8);
        }
        v = js_fn_value(v);
        if (!ts_node_is_null(v) && !ts_node_is_null(nm)) {
            const char *nt = ts_node_type(nm);
            if (!strcmp(nt, "identifier") || !strcmp(nt, "property_identifier") ||
                !strcmp(nt, "string") || !strcmp(nt, "private_property_identifier")) {
                *kind = ts_node_type(v);
                *name_node = nm;
                return 1;
            }
        }
    }

    if (!emit) return 0;

    /* OCaml: name a `let` by its pattern only; the body holds other names. */
    if (!strcmp(lang->name, "ocaml") && !strcmp(type, "value_definition")) {
        uint32_t c = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < c; i++) {
            TSNode lb = ts_node_named_child(node, i);
            if (strcmp(ts_node_type(lb), "let_binding")) continue;
            TSNode pat = ts_node_child_by_field_name(lb, "pattern", 7);
            if (!ts_node_is_null(pat)) {
                *name_node = find_fallback_name(lang, pat);
                return 1;
            }
            break;
        }
    }

    /* Field-name lookup is meaningless on a C `declaration` node (its
     * top-level field is `declarator`, not `name`). */
    int try_field = lang->name_field &&
                    !(is_c_family(lang) && strcmp(type, "declaration") == 0);
    if (try_field)
        *name_node = ts_node_child_by_field_name(
            node, lang->name_field, (uint32_t)strlen(lang->name_field));
    if (ts_node_is_null(*name_node))
        *name_node = find_fallback_name(lang, subject);
    return 1;
}

static void walk_collect(duk_context *ctx, const char *src,
                         const lang_def_t *lang,
                         TSNode node, duk_idx_t arr_idx, duk_uarridx_t *out_i)
{
    TSNode name_node;
    const char *kind_label;

    if (symbol_info(lang, node, &name_node, &kind_label)) {
        TSPoint p = ts_node_start_point(node);

        duk_push_object(ctx);

        if (!ts_node_is_null(name_node)) {
            push_node_text(ctx, src, name_node);
        } else {
            duk_push_string(ctx, "(anonymous)");
        }
        duk_put_prop_string(ctx, -2, "name");

        duk_push_string(ctx, kind_label);
        duk_put_prop_string(ctx, -2, "kind");

        duk_push_uint(ctx, p.row + 1);          /* 1-based */
        duk_put_prop_string(ctx, -2, "line");
        duk_push_uint(ctx, p.column + 1);
        duk_put_prop_string(ctx, -2, "column");

        push_signature(ctx, src, node);
        duk_put_prop_string(ctx, -2, "signature");

        duk_push_uint(ctx, ts_node_start_byte(node));
        duk_put_prop_string(ctx, -2, "startByte");
        duk_push_uint(ctx, ts_node_end_byte(node));
        duk_put_prop_string(ctx, -2, "endByte");

        duk_put_prop_index(ctx, arr_idx, (*out_i)++);
    }

    uint32_t n = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < n; i++) {
        walk_collect(ctx, src, lang,
                     ts_node_named_child(node, i), arr_idx, out_i);
    }
}

/* Recursive serializer: push a JS object describing `node` onto the
 * duktape stack. Used by parse() to materialize the entire tree as
 * nested plain objects.
 *
 * include_text:    if true, attach a `text` field with the source
 *                  bytes covering this node. Off by default to keep
 *                  result size manageable for big files.
 * include_unnamed: if true, walk ALL children (named + anonymous —
 *                  e.g. keywords, punctuation). Off by default; most
 *                  callers want only the named (semantic) nodes. */
static void push_node_tree(duk_context *ctx, TSNode node, const char *src,
                           int include_text, int include_unnamed)
{
    duk_idx_t obj = duk_push_object(ctx);

    duk_push_string(ctx, ts_node_type(node));
    duk_put_prop_string(ctx, obj, "type");

    TSPoint sp = ts_node_start_point(node);
    duk_push_uint(ctx, sp.row + 1);
    duk_put_prop_string(ctx, obj, "line");
    duk_push_uint(ctx, sp.column + 1);
    duk_put_prop_string(ctx, obj, "column");

    duk_push_uint(ctx, ts_node_start_byte(node));
    duk_put_prop_string(ctx, obj, "startByte");
    duk_push_uint(ctx, ts_node_end_byte(node));
    duk_put_prop_string(ctx, obj, "endByte");

    duk_push_boolean(ctx, ts_node_is_error(node));
    duk_put_prop_string(ctx, obj, "isError");
    duk_push_boolean(ctx, ts_node_has_error(node));
    duk_put_prop_string(ctx, obj, "hasError");

    if (include_text) {
        uint32_t s = ts_node_start_byte(node);
        uint32_t e = ts_node_end_byte(node);
        duk_push_lstring(ctx, src + s, (duk_size_t)(e - s));
        duk_put_prop_string(ctx, obj, "text");
    }

    /* Children — named-only by default. Each child is recursed and
     * placed at its index in the children array. */
    uint32_t n = include_unnamed
        ? ts_node_child_count(node)
        : ts_node_named_child_count(node);
    duk_idx_t children = duk_push_array(ctx);
    for (uint32_t i = 0; i < n; i++) {
        TSNode child = include_unnamed
            ? ts_node_child(node, i)
            : ts_node_named_child(node, i);
        push_node_tree(ctx, child, src, include_text, include_unnamed);
        duk_put_prop_index(ctx, children, i);
    }
    duk_put_prop_string(ctx, obj, "children");
}

static duk_ret_t es_parse(duk_context *ctx)
{
    duk_size_t src_sz;
    const char *src = REQUIRE_LSTRING(ctx, 0, &src_sz,
        "parse: first argument must be the source string");
    const char *lang_name = REQUIRE_STRING(ctx, 1,
        "parse: second argument must be the language name");

    /* opts: {strict, includeText, includeUnnamed} — all optional. */
    int strict = 0;
    int include_text = 0;
    int include_unnamed = 0;
    if (duk_is_object(ctx, 2)) {
        if (duk_get_prop_string(ctx, 2, "strict"))
            strict = duk_to_boolean(ctx, -1);
        duk_pop(ctx);
        if (duk_get_prop_string(ctx, 2, "includeText"))
            include_text = duk_to_boolean(ctx, -1);
        duk_pop(ctx);
        if (duk_get_prop_string(ctx, 2, "includeUnnamed"))
            include_unnamed = duk_to_boolean(ctx, -1);
        duk_pop(ctx);
    }

    const lang_def_t *lang = find_language(lang_name);
    if (!lang)
        RP_THROW(ctx, "parse: unsupported language '%s'", lang_name);
    /* parse() accepts grammars even without extractSymbols support
     * (fn_node_types == NULL) — yaml, toml, markdown, elixir. */

    TSParser *parser = ts_parser_new();
    if (!parser)
        RP_THROW(ctx, "parse: ts_parser_new failed");
    if (!ts_parser_set_language(parser, lang->get_language())) {
        ts_parser_delete(parser);
        RP_THROW(ctx,
            "parse: ts_parser_set_language failed for '%s' "
            "(grammar ABI mismatch with runtime?)", lang_name);
    }

    TSTree *tree = ts_parser_parse_string(parser, NULL, src, (uint32_t)src_sz);
    if (!tree) {
        ts_parser_delete(parser);
        RP_THROW(ctx, "parse: parse failed");
    }

    TSNode root = ts_tree_root_node(tree);
    if (strict && ts_node_has_error(root)) {
        ts_tree_delete(tree);
        ts_parser_delete(parser);
        RP_THROW(ctx,
            "parse: parse error(s) detected in %s source (strict mode). "
            "Without strict, you get the partial tree with hasError=true "
            "on the affected nodes.",
            lang_name);
    }

    push_node_tree(ctx, root, src, include_text, include_unnamed);

    ts_tree_delete(tree);
    ts_parser_delete(parser);
    return 1;
}

/* Hidden-symbol property under which extractSymbols retains the source
 * string on the result, so extract() can slice it later. Hidden symbols
 * are invisible + non-writable from JS and are carried across
 * rampart-thread object copies (the copy enumerator includes hidden
 * symbols). */
#define TS_SRC_SYM DUK_HIDDEN_SYMBOL("ts_src")

/* Push src[startByte, endByte) as a string, reading the byte offsets
 * from the symbol object at `sym_idx`. Bounds-checked against src_sz —
 * an out-of-range slice means the retained source and the offsets have
 * gotten out of sync, which cannot happen for an untouched result. */
static void push_symbol_slice(duk_context *ctx, const char *src,
                              duk_size_t src_sz, duk_idx_t sym_idx)
{
    if (!duk_is_object(ctx, sym_idx))
        RP_THROW(ctx, "extract: resolved value is not a symbol object");

    duk_get_prop_string(ctx, sym_idx, "startByte");
    if (!duk_is_number(ctx, -1))
        RP_THROW(ctx, "extract: symbol has no startByte");
    duk_uint_t s = duk_get_uint(ctx, -1);
    duk_pop(ctx);

    duk_get_prop_string(ctx, sym_idx, "endByte");
    if (!duk_is_number(ctx, -1))
        RP_THROW(ctx, "extract: symbol has no endByte");
    duk_uint_t e = duk_get_uint(ctx, -1);
    duk_pop(ctx);

    if (e < s || (duk_size_t)e > src_sz)
        RP_THROW(ctx,
            "extract: byte range [%u,%u) out of bounds for retained "
            "source (%zu bytes)", (unsigned)s, (unsigned)e, (size_t)src_sz);

    duk_push_lstring(ctx, src + s, (duk_size_t)(e - s));
}

/* result.extract(indexOrName) -> the source substring for that symbol.
 * Number: index into result.symbols. String: first symbol whose name
 * matches. Slices the source stashed on the result at TS_SRC_SYM. */
static duk_ret_t es_extract(duk_context *ctx)
{
    duk_push_this(ctx);
    duk_idx_t this_idx = duk_normalize_index(ctx, -1);

    if (!duk_get_prop_string(ctx, this_idx, TS_SRC_SYM))
        RP_THROW(ctx, "extract: no source retained on this result "
                      "(was it produced by extractSymbols?)");
    duk_size_t src_sz;
    /* The result object owns this string, so the pointer stays valid
     * for the life of the call even though it is only a stack temp. */
    const char *src = duk_get_lstring(ctx, -1, &src_sz);

    duk_get_prop_string(ctx, this_idx, "symbols");
    duk_idx_t syms_idx = duk_normalize_index(ctx, -1);

    if (duk_is_number(ctx, 0)) {
        duk_uarridx_t i = (duk_uarridx_t)duk_get_uint(ctx, 0);
        duk_get_prop_index(ctx, syms_idx, i);
        if (!duk_is_object(ctx, -1))
            RP_THROW(ctx, "extract: no symbol at index %u", (unsigned)i);
    } else {
        const char *want = REQUIRE_STRING(ctx, 0,
            "extract: argument must be a symbol index (number) or "
            "name (string)");
        duk_size_t n = duk_get_length(ctx, syms_idx);
        duk_size_t i;
        int found = 0;
        for (i = 0; i < n; i++) {
            duk_get_prop_index(ctx, syms_idx, (duk_uarridx_t)i);
            duk_get_prop_string(ctx, -1, "name");
            const char *nm = duk_get_string(ctx, -1);
            duk_pop(ctx);                 /* name */
            if (nm && strcmp(nm, want) == 0) { found = 1; break; }
            duk_pop(ctx);                 /* symbol */
        }
        if (!found)
            RP_THROW(ctx, "extract: no symbol named '%s'", want);
    }

    /* resolved symbol is on the stack top */
    push_symbol_slice(ctx, src, src_sz, duk_get_top_index(ctx));
    return 1;
}

static duk_ret_t es_extractSymbols(duk_context *ctx)
{
    duk_size_t src_sz;
    const char *src = REQUIRE_LSTRING(ctx, 0, &src_sz,
        "extractSymbols: first argument must be the source string");
    const char *lang_name = REQUIRE_STRING(ctx, 1,
        "extractSymbols: second argument must be the language name");

    /* Optional third arg: opts object (or undefined). Currently honored:
     *   strict (bool)  — throw on any parse error (ERROR node anywhere
     *                    in the tree). Default false: caller gets
     *                    partial results plus the hasErrors flag. */
    int strict = 0;
    if (duk_is_object(ctx, 2)) {
        if (duk_get_prop_string(ctx, 2, "strict"))
            strict = duk_to_boolean(ctx, -1);
        duk_pop(ctx);
    }

    const lang_def_t *lang = find_language(lang_name);
    if (!lang)
        RP_THROW(ctx, "extractSymbols: unsupported language '%s'", lang_name);
    if (!lang->fn_node_types[0])
        RP_THROW(ctx,
            "extractSymbols: '%s' is bundled but not exposed for symbol "
            "extraction (no LANGUAGES[] fn_node_types defined). Use "
            "parse() instead, or extract symbols from the raw tree.",
            lang_name);

    TSParser *parser = ts_parser_new();
    if (!parser)
        RP_THROW(ctx, "extractSymbols: ts_parser_new failed");
    if (!ts_parser_set_language(parser, lang->get_language())) {
        ts_parser_delete(parser);
        RP_THROW(ctx,
            "extractSymbols: ts_parser_set_language failed for '%s' "
            "(grammar ABI mismatch with runtime?)", lang_name);
    }

    TSTree *tree = ts_parser_parse_string(parser, NULL, src, (uint32_t)src_sz);
    if (!tree) {
        ts_parser_delete(parser);
        RP_THROW(ctx, "extractSymbols: parse failed");
    }

    TSNode root = ts_tree_root_node(tree);
    int has_error = ts_node_has_error(root) ? 1 : 0;

    if (strict && has_error) {
        ts_tree_delete(tree);
        ts_parser_delete(parser);
        RP_THROW(ctx,
            "extractSymbols: parse error(s) detected in %s source "
            "(strict mode). Tree-sitter is fault-tolerant — without "
            "strict mode you get the partial results plus hasErrors=true.",
            lang_name);
    }

    /* Build the wrapper object: { symbols: [...], hasErrors: bool }. */
    duk_idx_t obj_idx = duk_push_object(ctx);

    duk_idx_t arr_idx = duk_push_array(ctx);
    duk_uarridx_t out_i = 0;
    walk_collect(ctx, src, lang, root, arr_idx, &out_i);
    duk_put_prop_string(ctx, obj_idx, "symbols");

    duk_push_boolean(ctx, has_error);
    duk_put_prop_string(ctx, obj_idx, "hasErrors");

    /* Retain the source (by reference — refcounted interned string) so
     * extract() can slice it on demand. Hidden symbol: invisible and
     * non-writable from JS, and carried across thread copies. */
    duk_dup(ctx, 0);
    duk_put_prop_string(ctx, obj_idx, TS_SRC_SYM);

    /* extract(indexOrName) method. Left enumerable on purpose: the
     * rampart-thread copy enumerator skips non-enumerable, non-hidden
     * properties, so a non-enumerable method would be lost on .exec;
     * enumerable, its c-function pointer is carried by copy_any. */
    duk_push_c_function(ctx, es_extract, 1);
    duk_put_prop_string(ctx, obj_idx, "extract");

    ts_tree_delete(tree);
    ts_parser_delete(parser);
    return 1;
}

/* **************************************************
   Queries
   ************************************************** */

#define TSQ_ERRSZ 512

/* Compile a query; on failure fill err with a message naming the offending
 * token and its line/column within the pattern, and return NULL. */
static TSQuery *compile_query(const TSLanguage *language, const char *lang_name,
                              const char *pat, uint32_t pat_len, char *err)
{
    uint32_t off = 0;
    TSQueryError et = TSQueryErrorNone;
    TSQuery *q = ts_query_new(language, pat, pat_len, &off, &et);
    if (q) return q;

    uint32_t line = 1, col = 1, i, tlen = 0;
    for (i = 0; i < off && i < pat_len; i++) {
        if (pat[i] == '\n') { line++; col = 1; } else col++;
    }
    while (off + tlen < pat_len && tlen < 64) {
        char c = pat[off + tlen];
        if (!(c == '_' || c == '-' || c == '.' || (c >= '0' && c <= '9') ||
              (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')))
            break;
        tlen++;
    }
    const char *what =
        et == TSQueryErrorNodeType ? "unknown node type" :
        et == TSQueryErrorField    ? "unknown field name" :
        et == TSQueryErrorCapture  ? "unknown capture name" :
        et == TSQueryErrorStructure? "impossible pattern structure" :
        et == TSQueryErrorLanguage ? "language error" : "syntax error";
    if (tlen && (et == TSQueryErrorNodeType || et == TSQueryErrorField ||
                 et == TSQueryErrorCapture))
        snprintf(err, TSQ_ERRSZ,
                 "%s '%.*s' for language '%s' at line %u, column %u of the "
                 "pattern (see grammarInfo('%s') for valid names)",
                 what, (int)tlen, pat + off, lang_name, line, col, lang_name);
    else
        snprintf(err, TSQ_ERRSZ, "%s at line %u, column %u of the pattern",
                 what, line, col);
    return NULL;
}

/* Text predicates.  Tree-sitter parses #eq? etc. but leaves evaluating
 * them to the binding.  Directives ending in '!' are accepted and ignored. */
enum { PR_EQ, PR_MATCH, PR_ANYOF };

typedef struct {
    int op, negate, any;
    uint32_t cap;
    int rhs_cap_ok;  uint32_t rhs_cap;       /* #eq? @a @b */
    const char *str; uint32_t str_len;      /* #eq? @a "x" */
    regex_t re; int re_ok;                  /* #match? */
    uint32_t set_start, set_n;              /* #any-of?: string ids */
    uint32_t pattern;
} tsq_pred_t;

typedef struct {
    tsq_pred_t *p;
    uint32_t n;
    uint32_t *set;                          /* string ids for #any-of? */
    uint32_t nset;
} tsq_preds_t;

typedef struct { char *buf; size_t sz; } tsq_scratch_t;   /* per call */

static void preds_free(tsq_preds_t *ps)
{
    for (uint32_t i = 0; i < ps->n; i++)
        if (ps->p[i].re_ok) regfree(&ps->p[i].re);
    free(ps->p);
    free(ps->set);
    memset(ps, 0, sizeof(*ps));
}

/* Collect and validate every predicate of q.  Returns 0 and fills err on
 * an unknown predicate, bad arguments or a bad regex. */
static int preds_build(TSQuery *q, tsq_preds_t *ps, char *err)
{
    uint32_t np = ts_query_pattern_count(q);
    memset(ps, 0, sizeof(*ps));

    for (uint32_t pi = 0; pi < np; pi++) {
        uint32_t nsteps = 0;
        const TSQueryPredicateStep *st = ts_query_predicates_for_pattern(q, pi, &nsteps);
        uint32_t i = 0;
        while (i < nsteps) {
            uint32_t s = i, nargs;
            while (i < nsteps && st[i].type != TSQueryPredicateStepTypeDone) i++;
            nargs = i - s;              /* includes the predicate name */
            i++;                        /* skip Done */
            if (!nargs || st[s].type != TSQueryPredicateStepTypeString) {
                snprintf(err, TSQ_ERRSZ, "malformed predicate in pattern %u", pi);
                return 0;
            }
            uint32_t nl;
            const char *name = ts_query_string_value_for_id(q, st[s].value_id, &nl);
            if (nl && name[nl - 1] == '!') continue;     /* directive */

            tsq_pred_t pr;
            memset(&pr, 0, sizeof(pr));
            pr.pattern = pi;
            const char *base = name;
            if (!strncmp(base, "not-", 4)) { pr.negate = 1; base += 4; }
            if (!strncmp(base, "any-", 4)) { pr.any = 1;    base += 4; }
            if (!pr.negate && !strncmp(base, "not-", 4)) { pr.negate = 1; base += 4; }

            if      (!strcmp(base, "eq?"))    pr.op = PR_EQ;
            else if (!strcmp(base, "match?")) pr.op = PR_MATCH;
            else if (!strcmp(base, "any-of?") || (pr.any && !strcmp(base, "of?"))) {
                pr.op = PR_ANYOF; pr.any = 0;
            }
            else {
                snprintf(err, TSQ_ERRSZ, "unsupported predicate '#%.*s' (supported: "
                         "#eq? #not-eq? #any-eq? #match? #not-match? #any-match? "
                         "#any-of? #not-any-of?)", (int)nl, name);
                return 0;
            }
            if (nargs < 3 || st[s + 1].type != TSQueryPredicateStepTypeCapture) {
                snprintf(err, TSQ_ERRSZ, "#%.*s needs a capture followed by "
                         "at least one argument", (int)nl, name);
                return 0;
            }
            pr.cap = st[s + 1].value_id;

            if (pr.op == PR_EQ) {
                if (nargs != 3) {
                    snprintf(err, TSQ_ERRSZ, "#%.*s takes exactly two arguments", (int)nl, name);
                    return 0;
                }
                if (st[s + 2].type == TSQueryPredicateStepTypeCapture) {
                    pr.rhs_cap_ok = 1;
                    pr.rhs_cap = st[s + 2].value_id;
                } else
                    pr.str = ts_query_string_value_for_id(q, st[s + 2].value_id, &pr.str_len);
            } else if (pr.op == PR_MATCH) {
                if (nargs != 3 || st[s + 2].type != TSQueryPredicateStepTypeString) {
                    snprintf(err, TSQ_ERRSZ, "#%.*s takes a capture and a regex string", (int)nl, name);
                    return 0;
                }
                uint32_t rl;
                const char *rx = ts_query_string_value_for_id(q, st[s + 2].value_id, &rl);
                int rc = regcomp(&pr.re, rx, REG_EXTENDED | REG_NOSUB);
                if (rc) {
                    char rerr[128];
                    regerror(rc, &pr.re, rerr, sizeof(rerr));
                    snprintf(err, TSQ_ERRSZ, "bad regex /%.*s/ in #%.*s: %s",
                             (int)rl, rx, (int)nl, name, rerr);
                    return 0;
                }
                pr.re_ok = 1;
            } else {
                pr.set_start = ps->nset;
                for (uint32_t a = s + 2; a < s + nargs; a++) {
                    if (st[a].type != TSQueryPredicateStepTypeString) {
                        snprintf(err, TSQ_ERRSZ, "#%.*s takes a capture and strings", (int)nl, name);
                        return 0;
                    }
                    uint32_t *ns = realloc(ps->set, sizeof(uint32_t) * (ps->nset + 1));
                    if (!ns) { snprintf(err, TSQ_ERRSZ, "out of memory"); return 0; }
                    ps->set = ns;
                    ps->set[ps->nset++] = st[a].value_id;
                    pr.set_n++;
                }
            }
            tsq_pred_t *np2 = realloc(ps->p, sizeof(tsq_pred_t) * (ps->n + 1));
            if (!np2) {
                if (pr.re_ok) regfree(&pr.re);
                snprintf(err, TSQ_ERRSZ, "out of memory");
                return 0;
            }
            ps->p = np2;
            ps->p[ps->n++] = pr;
        }
    }
    return 1;
}

static int node_text_eq(const char *src, TSNode n, const char *s, uint32_t len)
{
    uint32_t a = ts_node_start_byte(n), b = ts_node_end_byte(n);
    return (b - a) == len && memcmp(src + a, s, len) == 0;
}

static int pred_test_node(TSQuery *q, tsq_preds_t *ps, tsq_pred_t *pr,
                          const TSQueryMatch *m, const char *src, TSNode n,
                          tsq_scratch_t *sc)
{
    int r = 0;
    if (pr->op == PR_EQ) {
        if (pr->rhs_cap_ok) {
            for (uint16_t i = 0; i < m->capture_count; i++) {
                if (m->captures[i].index == pr->rhs_cap) {
                    TSNode o = m->captures[i].node;
                    uint32_t a = ts_node_start_byte(o);
                    r = node_text_eq(src, n, src + a, ts_node_end_byte(o) - a);
                    break;
                }
            }
        } else
            r = node_text_eq(src, n, pr->str, pr->str_len);
    } else if (pr->op == PR_MATCH) {
        uint32_t a = ts_node_start_byte(n), len = ts_node_end_byte(n) - a;
        if ((size_t)len + 1 > sc->sz) {
            char *nb = realloc(sc->buf, (size_t)len + 1);
            if (!nb) return 0;
            sc->buf = nb;
            sc->sz = (size_t)len + 1;
        }
        memcpy(sc->buf, src + a, len);
        sc->buf[len] = '\0';
        r = regexec(&pr->re, sc->buf, 0, NULL, 0) == 0;
    } else {
        for (uint32_t k = 0; k < pr->set_n && !r; k++) {
            uint32_t sl;
            const char *sv = ts_query_string_value_for_id(q, ps->set[pr->set_start + k], &sl);
            r = node_text_eq(src, n, sv, sl);
        }
    }
    return pr->negate ? !r : r;
}

/* Apply the match's predicates.  Plain forms require every node of the
 * capture to pass (vacuously true); any-* forms require one. */
static int preds_pass(TSQuery *q, tsq_preds_t *ps, const TSQueryMatch *m,
                      const char *src, tsq_scratch_t *sc)
{
    for (uint32_t k = 0; k < ps->n; k++) {
        tsq_pred_t *pr = &ps->p[k];
        if (pr->pattern != m->pattern_index) continue;
        int seen = 0, passed = 0;
        for (uint16_t i = 0; i < m->capture_count; i++) {
            if (m->captures[i].index != pr->cap) continue;
            seen++;
            if (pred_test_node(q, ps, pr, m, src, m->captures[i].node, sc)) passed++;
        }
        if (pr->any ? passed == 0 : passed != seen) return 0;
    }
    return 1;
}

/* Compiled-query cache.  Compiling costs about as much as parsing a few
 * hundred lines, so queries are compiled once and shared.  A TSQuery and
 * its predicates are read-only after building; each call keeps its own
 * cursor and regex scratch buffer.  Entries are refcounted; an entry is
 * private (freed on release) when every slot is busy. */
#define QCACHE_N 32

typedef struct {
    const lang_def_t *lang;
    char *pat;
    uint32_t pat_len;
    TSQuery *q;
    tsq_preds_t ps;
    int refs, priv;
    uint64_t used;
} qent_t;

static qent_t qcache[QCACHE_N];
static uint64_t qcache_tick;
static pthread_mutex_t qcache_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t qcache_once = PTHREAD_ONCE_INIT;

static void qcache_prefork(void)  { pthread_mutex_lock(&qcache_lock); }
static void qcache_postfork(void) { pthread_mutex_unlock(&qcache_lock); }
/* the child has only the forking thread: other threads' refs are gone */
static void qcache_child(void)
{
    for (int i = 0; i < QCACHE_N; i++) qcache[i].refs = 0;
    pthread_mutex_unlock(&qcache_lock);
}
static void qcache_init(void)
{
    pthread_atfork(qcache_prefork, qcache_postfork, qcache_child);
}

static void qent_free(qent_t *e)
{
    preds_free(&e->ps);
    if (e->q) ts_query_delete(e->q);
    free(e->pat);
    memset(e, 0, sizeof(*e));
}

/* Return a compiled query for (lang, pat), or NULL with err filled. */
static qent_t *qcache_get(const lang_def_t *lang, const char *pat,
                          uint32_t pat_len, char *err)
{
    int i;
    pthread_mutex_lock(&qcache_lock);
    for (i = 0; i < QCACHE_N; i++) {
        qent_t *e = &qcache[i];
        if (e->q && e->lang == lang && e->pat_len == pat_len &&
            !memcmp(e->pat, pat, pat_len)) {
            e->refs++;
            e->used = ++qcache_tick;
            pthread_mutex_unlock(&qcache_lock);
            return e;
        }
    }
    pthread_mutex_unlock(&qcache_lock);

    qent_t n;
    memset(&n, 0, sizeof(n));
    n.q = compile_query(lang->get_language(), lang->name, pat, pat_len, err);
    if (!n.q) return NULL;
    if (!preds_build(n.q, &n.ps, err) || !(n.pat = malloc(pat_len ? pat_len : 1))) {
        if (!n.pat && !err[0]) snprintf(err, TSQ_ERRSZ, "out of memory");
        qent_free(&n);
        return NULL;
    }
    memcpy(n.pat, pat, pat_len);
    n.pat_len = pat_len;
    n.lang = lang;
    n.refs = 1;

    pthread_mutex_lock(&qcache_lock);
    int slot = -1;
    for (i = 0; i < QCACHE_N; i++) {
        qent_t *e = &qcache[i];
        if (!e->q) { if (slot < 0) slot = i; continue; }
        if (e->lang == lang && e->pat_len == pat_len &&
            !memcmp(e->pat, pat, pat_len)) {      /* another thread won */
            e->refs++;
            e->used = ++qcache_tick;
            pthread_mutex_unlock(&qcache_lock);
            qent_free(&n);
            return e;
        }
    }
    if (slot < 0) {                              /* evict least recently used */
        for (i = 0; i < QCACHE_N; i++)
            if (!qcache[i].refs && (slot < 0 || qcache[i].used < qcache[slot].used))
                slot = i;
        if (slot >= 0) qent_free(&qcache[slot]);
    }
    qent_t *e;
    if (slot >= 0) {
        e = &qcache[slot];
        *e = n;
        e->used = ++qcache_tick;
    } else {
        e = malloc(sizeof(qent_t));
        if (e) { *e = n; e->priv = 1; }
    }
    pthread_mutex_unlock(&qcache_lock);
    if (!e) {
        qent_free(&n);
        snprintf(err, TSQ_ERRSZ, "out of memory");
    }
    return e;
}

static void qcache_release(qent_t *e)
{
    pthread_mutex_lock(&qcache_lock);
    if (e->priv) {
        pthread_mutex_unlock(&qcache_lock);
        qent_free(e);
        free(e);
        return;
    }
    e->refs--;
    pthread_mutex_unlock(&qcache_lock);
}

static void push_pos_props(duk_context *ctx, duk_idx_t obj, TSNode n)
{
    TSPoint sp = ts_node_start_point(n), ep = ts_node_end_point(n);
    duk_push_uint(ctx, sp.row + 1);     duk_put_prop_string(ctx, obj, "line");
    duk_push_uint(ctx, sp.column + 1);  duk_put_prop_string(ctx, obj, "column");
    duk_push_uint(ctx, ep.row + 1);     duk_put_prop_string(ctx, obj, "endLine");
    duk_push_uint(ctx, ep.column + 1);  duk_put_prop_string(ctx, obj, "endColumn");
    duk_push_uint(ctx, ts_node_start_byte(n)); duk_put_prop_string(ctx, obj, "startByte");
    duk_push_uint(ctx, ts_node_end_byte(n));   duk_put_prop_string(ctx, obj, "endByte");
}

typedef struct {
    int strict;
    duk_uarridx_t limit;            /* 0 = no limit */
    uint32_t start_line, end_line;  /* 1-based inclusive; 0 = unset */
} tsq_opts_t;

static void get_query_opts(duk_context *ctx, duk_idx_t idx, tsq_opts_t *o)
{
    memset(o, 0, sizeof(*o));
    if (!duk_is_object(ctx, idx)) return;
    if (duk_get_prop_string(ctx, idx, "strict")) o->strict = duk_to_boolean(ctx, -1);
    duk_pop(ctx);
    if (duk_get_prop_string(ctx, idx, "limit") && duk_is_number(ctx, -1))
        o->limit = (duk_uarridx_t)duk_get_uint(ctx, -1);
    duk_pop(ctx);
    if (duk_get_prop_string(ctx, idx, "startLine") && duk_is_number(ctx, -1))
        o->start_line = (uint32_t)duk_get_uint(ctx, -1);
    duk_pop(ctx);
    if (duk_get_prop_string(ctx, idx, "endLine") && duk_is_number(ctx, -1))
        o->end_line = (uint32_t)duk_get_uint(ctx, -1);
    duk_pop(ctx);
}

static void set_cursor_range(TSQueryCursor *cur, const tsq_opts_t *o)
{
    if (!o->start_line && !o->end_line) return;
    TSPoint s = { o->start_line ? o->start_line - 1 : 0, 0 };
    TSPoint e = { o->end_line ? o->end_line : UINT32_MAX, 0 };
    ts_query_cursor_set_point_range(cur, s, e);
}

/* ts.query(source, language, pattern [, opts]) */
static duk_ret_t es_query(duk_context *ctx)
{
    duk_size_t src_sz, pat_sz;
    const char *src = REQUIRE_LSTRING(ctx, 0, &src_sz,
        "query: first argument must be the source string");
    const char *lang_name = REQUIRE_STRING(ctx, 1,
        "query: second argument must be the language name");
    const char *pat = REQUIRE_LSTRING(ctx, 2, &pat_sz,
        "query: third argument must be the query pattern string");
    tsq_opts_t o;
    char err[TSQ_ERRSZ];

    get_query_opts(ctx, 3, &o);
    const lang_def_t *lang = find_language(lang_name);
    if (!lang)
        RP_THROW(ctx, "query: unsupported language '%s'", lang_name);

    /* compile before parsing so a bad pattern fails fast */
    err[0] = '\0';
    qent_t *qe = qcache_get(lang, pat, (uint32_t)pat_sz, err);
    if (!qe)
        RP_THROW(ctx, "query: %s", err);
    TSQuery *q = qe->q;
    tsq_preds_t *ps = &qe->ps;
    tsq_scratch_t sc = { NULL, 0 };

    TSParser *parser = ts_parser_new();
    TSTree *tree = NULL;
    if (parser && ts_parser_set_language(parser, lang->get_language()))
        tree = ts_parser_parse_string(parser, NULL, src, (uint32_t)src_sz);
    if (parser) ts_parser_delete(parser);
    if (!tree) {
        qcache_release(qe);
        RP_THROW(ctx, "query: parse failed");
    }
    TSNode root = ts_tree_root_node(tree);
    int has_error = ts_node_has_error(root) ? 1 : 0;
    if (o.strict && has_error) {
        ts_tree_delete(tree);
        qcache_release(qe);
        RP_THROW(ctx, "query: parse error(s) detected in %s source (strict mode)", lang_name);
    }

    TSQueryCursor *cur = ts_query_cursor_new();
    set_cursor_range(cur, &o);
    ts_query_cursor_exec(cur, q, root);

    duk_idx_t obj = duk_push_object(ctx);
    duk_idx_t arr = duk_push_array(ctx);
    duk_uarridx_t nm = 0;
    int truncated = 0;
    TSQueryMatch m;

    while (ts_query_cursor_next_match(cur, &m)) {
        if (ps->n && !preds_pass(q, ps, &m, src, &sc)) continue;
        if (o.limit && nm >= o.limit) { truncated = 1; break; }

        duk_idx_t mo = duk_push_object(ctx);
        duk_push_uint(ctx, m.pattern_index);
        duk_put_prop_string(ctx, mo, "pattern");
        duk_idx_t ca = duk_push_array(ctx);
        duk_uarridx_t nc = 0;
        for (uint16_t i = 0; i < m.capture_count; i++) {
            uint32_t cl;
            const char *cn = ts_query_capture_name_for_id(q, m.captures[i].index, &cl);
            if (cl && cn[0] == '_') continue;      /* private capture */
            TSNode n = m.captures[i].node;
            duk_idx_t co = duk_push_object(ctx);
            duk_push_lstring(ctx, cn, cl);
            duk_put_prop_string(ctx, co, "name");
            duk_push_string(ctx, ts_node_type(n));
            duk_put_prop_string(ctx, co, "type");
            push_node_text(ctx, src, n);
            duk_put_prop_string(ctx, co, "text");
            push_pos_props(ctx, co, n);
            duk_put_prop_index(ctx, ca, nc++);
        }
        duk_put_prop_string(ctx, mo, "captures");
        duk_put_prop_index(ctx, arr, nm++);
    }
    duk_put_prop_string(ctx, obj, "matches");
    duk_push_boolean(ctx, has_error);
    duk_put_prop_string(ctx, obj, "hasErrors");
    duk_push_boolean(ctx, truncated);
    duk_put_prop_string(ctx, obj, "truncated");

    ts_query_cursor_delete(cur);
    ts_tree_delete(tree);
    free(sc.buf);
    qcache_release(qe);
    return 1;
}

/* Built-in reference patterns.  Each pattern captures @name and one
 * @ref.<kind> node: call = bare name, member = a.b() / a->b() / A::b(),
 * new = constructor, macro = rust macro!, command = shell command. */
typedef struct { const char *lang; const char *pattern; } ref_def_t;

#define JS_REFS \
    "(call_expression function: (identifier) @name) @ref.call\n" \
    "(call_expression function: (member_expression property: (property_identifier) @name)) @ref.member\n" \
    "(new_expression constructor: (identifier) @name) @ref.new\n" \
    "(new_expression constructor: (member_expression property: (property_identifier) @name)) @ref.new\n"

static const ref_def_t REF_DEFS[] = {
    { "c",
      "(call_expression function: (identifier) @name) @ref.call\n"
      "(call_expression function: (field_expression field: (field_identifier) @name)) @ref.member\n" },
    /* qualified/template names are reduced to the final name in C */
    { "cpp",
      "(call_expression function: (identifier) @name (#not-eq? @name \"typeid\")) @ref.call\n"
      "(call_expression function: (template_function name: (identifier) @_n) @name\n"
      "  (#not-any-of? @_n \"static_cast\" \"dynamic_cast\" \"reinterpret_cast\" \"const_cast\")) @ref.call\n"
      "(call_expression function: (qualified_identifier) @name) @ref.member\n"
      "(call_expression function: (field_expression field: (field_identifier) @name)) @ref.member\n"
      "(call_expression function: (field_expression field: (template_method) @name)) @ref.member\n"
      "(new_expression type: [(type_identifier) (qualified_identifier) (template_type)] @name) @ref.new\n"
      "(declaration type: [(type_identifier) (qualified_identifier) (template_type)] @name\n"
      "  declarator: (init_declarator value: (argument_list))) @ref.new\n"
      "(compound_statement (declaration type: [(type_identifier) (qualified_identifier) (template_type)] @name\n"
      "  declarator: (function_declarator)) @ref.new)\n" },
    { "javascript", JS_REFS },
    { "typescript", JS_REFS },
    { "tsx",        JS_REFS },
    { "python",
      "(call function: (identifier) @name) @ref.call\n"
      "(call function: (attribute attribute: (identifier) @name)) @ref.member\n" },
    { "java",
      "(method_invocation !object name: (identifier) @name) @ref.call\n"
      "(method_invocation object: (_) name: (identifier) @name) @ref.member\n"
      "(object_creation_expression type: (type_identifier) @name) @ref.new\n"
      "(object_creation_expression type: (generic_type (type_identifier) @name)) @ref.new\n" },
    { "go",
      "(call_expression function: (identifier) @name) @ref.call\n"
      "(call_expression function: (selector_expression field: (field_identifier) @name)) @ref.member\n" },
    { "rust",
      "(call_expression function: (identifier) @name) @ref.call\n"
      "(call_expression function: (field_expression field: (field_identifier) @name)) @ref.member\n"
      "(call_expression function: (scoped_identifier name: (identifier) @name)) @ref.member\n"
      "(call_expression function: (generic_function function: (identifier) @name)) @ref.call\n"
      "(call_expression function: (generic_function function: (scoped_identifier name: (identifier) @name))) @ref.member\n"
      "(macro_invocation macro: (identifier) @name) @ref.macro\n" },
    { "csharp",
      "(invocation_expression function: (identifier) @name) @ref.call\n"
      "(invocation_expression function: (generic_name (identifier) @name)) @ref.call\n"
      "(invocation_expression function: (member_access_expression name: (identifier) @name)) @ref.member\n"
      "(invocation_expression function: (member_access_expression name: (generic_name (identifier) @name))) @ref.member\n"
      "(object_creation_expression type: (identifier) @name) @ref.new\n"
      "(object_creation_expression type: (generic_name (identifier) @name)) @ref.new\n" },
    { "ruby",
      "(call receiver: (constant) @name method: (identifier) @_m (#eq? @_m \"new\")) @ref.new\n"
      "(call receiver: (_) method: (identifier) @name) @ref.member\n"
      "(call !receiver method: (identifier) @name) @ref.call\n" },
    { "bash",
      "(command name: (command_name (word) @name)) @ref.command\n" },
    { "kotlin",
      "(call_expression . (simple_identifier) @name) @ref.call\n"
      "(call_expression . (navigation_expression (navigation_suffix (simple_identifier) @name))) @ref.member\n" },
    { "swift",
      "(call_expression . (simple_identifier) @name) @ref.call\n"
      "(call_expression . (navigation_expression (navigation_suffix (simple_identifier) @name))) @ref.member\n" },
    { "php",
      "(function_call_expression function: (name) @name) @ref.call\n"
      "(function_call_expression function: (qualified_name (name) @name)) @ref.call\n"
      "(member_call_expression name: (name) @name) @ref.member\n"
      "(nullsafe_member_call_expression name: (name) @name) @ref.member\n"
      "(scoped_call_expression name: (name) @name) @ref.member\n"
      "(object_creation_expression (name) @name) @ref.new\n"
      "(object_creation_expression (qualified_name (name) @name)) @ref.new\n" },
    { "lua",
      "(function_call name: (identifier) @name) @ref.call\n"
      "(function_call name: (dot_index_expression field: (identifier) @name)) @ref.member\n"
      "(function_call name: (method_index_expression method: (identifier) @name)) @ref.member\n" },
    { "dart",
      "(_ (identifier) @name @ref.call . (selector (argument_part)))\n"
      "(_ (selector (unconditional_assignable_selector (identifier) @name @ref.member)) . (selector (argument_part)))\n" },
    { "scala",
      "(call_expression function: (identifier) @name) @ref.call\n"
      "(call_expression function: (field_expression field: (identifier) @name)) @ref.member\n"
      "(call_expression function: (generic_function function: (identifier) @name)) @ref.call\n"
      "(instance_expression (type_identifier) @name) @ref.new\n" },
    { "haskell",
      "(apply function: (variable) @name) @ref.call\n"
      "(apply function: (qualified (variable) @name)) @ref.member\n" },
    { "ocaml",
      "(application_expression function: (value_path . (value_name) @name .)) @ref.call\n"
      "(application_expression function: (value_path (module_path) (value_name) @name)) @ref.member\n" },
    { NULL, NULL }
};

/* Reduce a qualified or templated name (a::b::c, f<T>, v<int>) to its
 * final plain name. */
static TSNode ref_name_node(TSNode n)
{
    for (int depth = 0; depth < 32; depth++) {
        const char *t = ts_node_type(n);
        TSNode inner = (TSNode){0};
        if (!strcmp(t, "qualified_identifier") || !strcmp(t, "template_function") ||
            !strcmp(t, "template_type") || !strcmp(t, "template_method") ||
            !strcmp(t, "scoped_identifier") || !strcmp(t, "scoped_type_identifier"))
            inner = ts_node_child_by_field_name(n, "name", 4);
        if (ts_node_is_null(inner)) return n;
        n = inner;
    }
    return n;
}

static const ref_def_t *find_ref_def(const char *name)
{
    for (int i = 0; REF_DEFS[i].lang; i++)
        if (!strcmp(REF_DEFS[i].lang, name)) return &REF_DEFS[i];
    return NULL;
}

/* Variable bindings that extractSymbols lists; as a caller they matter
 * only when no function encloses them. */
static int is_binding_kind(const char *k)
{
    return !strcmp(k, "property_declaration") || !strcmp(k, "val_definition") ||
           !strcmp(k, "val_declaration");
}

/* Nearest enclosing symbol of n (as extractSymbols reports it).  Dart puts
 * a function's body beside its signature, so look at the body's sibling. */
static int enclosing_symbol(const lang_def_t *lang, TSNode n,
                            TSNode *sym, TSNode *name_node, const char **kind)
{
    int dart = !strcmp(lang->name, "dart");
    TSNode b_sym = (TSNode){0}, b_name = (TSNode){0};
    const char *b_kind = NULL;

    for (TSNode p = ts_node_parent(n); !ts_node_is_null(p); p = ts_node_parent(p)) {
        TSNode fn = js_binding_fn(lang, p);
        if (!ts_node_is_null(fn) && (ts_node_start_byte(n) < ts_node_start_byte(fn) ||
                                     ts_node_end_byte(n) > ts_node_end_byte(fn)))
            continue;   /* e.g. the left side of `x.f = function(){}` */
        if (symbol_info(lang, p, name_node, kind)) {
            if (!is_binding_kind(*kind)) { *sym = p; return 1; }
            if (!b_kind) { b_sym = p; b_name = *name_node; b_kind = *kind; }
            continue;
        }
        /* JS/TS `const f = wrap(function () {...})`: the variable names the
         * code when no function does (Effect.fn, useCallback and the like) */
        if (!b_kind && is_js_family(lang) && !strcmp(ts_node_type(p), "variable_declarator")) {
            TSNode v = ts_node_child_by_field_name(p, "value", 5);
            TSNode nm = ts_node_child_by_field_name(p, "name", 4);
            if (!ts_node_is_null(v) && !ts_node_is_null(nm) &&
                !strcmp(ts_node_type(nm), "identifier") &&
                ts_node_start_byte(n) >= ts_node_start_byte(v) &&
                ts_node_end_byte(n) <= ts_node_end_byte(v)) {
                b_sym = p; b_name = nm; b_kind = "variable_declarator";
            }
        }
        if (dart && !strcmp(ts_node_type(p), "function_body")) {
            TSNode sig = ts_node_prev_named_sibling(p);
            if (ts_node_is_null(sig)) continue;
            if (symbol_info(lang, sig, name_node, kind)) { *sym = sig; return 1; }
            uint32_t c = ts_node_named_child_count(sig);
            for (uint32_t i = 0; i < c; i++) {
                TSNode ch = ts_node_named_child(sig, i);
                if (symbol_info(lang, ch, name_node, kind)) { *sym = ch; return 1; }
            }
        }
    }
    if (b_kind) { *sym = b_sym; *name_node = b_name; *kind = b_kind; return 1; }
    return 0;
}

typedef struct {
    TSNode name, ref;
    const char *kind;
    uint32_t pattern;
} ref_hit_t;

static int cmp_ref_hit(const void *a, const void *b)
{
    const ref_hit_t *x = a, *y = b;
    uint32_t xs = ts_node_start_byte(x->ref), ys = ts_node_start_byte(y->ref);
    if (xs != ys) return xs < ys ? -1 : 1;
    uint32_t xe = ts_node_end_byte(x->ref), ye = ts_node_end_byte(y->ref);
    if (xe != ye) return xe > ye ? -1 : 1;      /* outer call first */
    if (x->pattern != y->pattern) return x->pattern < y->pattern ? -1 : 1;
    return 0;
}

/* Push the trimmed source line containing byte `at`, capped. */
#define CONTEXT_MAX 200
static void push_line_context(duk_context *ctx, const char *src, duk_size_t src_sz,
                              uint32_t at)
{
    duk_size_t s = at, e = at;
    while (s > 0 && src[s - 1] != '\n') s--;
    while (e < src_sz && src[e] != '\n' && src[e] != '\r') e++;
    while (s < e && (src[s] == ' ' || src[s] == '\t')) s++;
    while (e > s && (src[e - 1] == ' ' || src[e - 1] == '\t')) e--;
    if (e - s > CONTEXT_MAX) {
        duk_push_lstring(ctx, src + s, CONTEXT_MAX);
        duk_push_string(ctx, "...");
        duk_concat(ctx, 2);
    } else
        duk_push_lstring(ctx, src + s, e - s);
}

/* ts.extractReferences(source, language [, opts]) */
static duk_ret_t es_extractReferences(duk_context *ctx)
{
    duk_size_t src_sz;
    const char *src = REQUIRE_LSTRING(ctx, 0, &src_sz,
        "extractReferences: first argument must be the source string");
    const char *lang_name = REQUIRE_STRING(ctx, 1,
        "extractReferences: second argument must be the language name");
    tsq_opts_t o;
    const char *want = NULL;
    duk_size_t want_len = 0;
    char err[TSQ_ERRSZ];

    get_query_opts(ctx, 2, &o);
    if (duk_is_object(ctx, 2)) {
        if (duk_get_prop_string(ctx, 2, "name") && duk_is_string(ctx, -1))
            want = duk_get_lstring(ctx, -1, &want_len);   /* opts holds it */
        duk_pop(ctx);
    }
    const lang_def_t *lang = find_language(lang_name);
    if (!lang)
        RP_THROW(ctx, "extractReferences: unsupported language '%s'", lang_name);
    const ref_def_t *rd = find_ref_def(lang_name);
    if (!rd)
        RP_THROW(ctx, "extractReferences: '%s' has no built-in reference "
                      "patterns; use query() instead", lang_name);

    err[0] = '\0';
    qent_t *qe = qcache_get(lang, rd->pattern, (uint32_t)strlen(rd->pattern), err);
    if (!qe)
        RP_THROW(ctx, "extractReferences: internal pattern for %s: %s", lang_name, err);
    TSQuery *q = qe->q;
    tsq_preds_t *ps = &qe->ps;
    tsq_scratch_t sc = { NULL, 0 };

    TSParser *parser = ts_parser_new();
    TSTree *tree = NULL;
    if (parser && ts_parser_set_language(parser, lang->get_language()))
        tree = ts_parser_parse_string(parser, NULL, src, (uint32_t)src_sz);
    if (parser) ts_parser_delete(parser);
    if (!tree) {
        qcache_release(qe);
        RP_THROW(ctx, "extractReferences: parse failed");
    }
    TSNode root = ts_tree_root_node(tree);
    int has_error = ts_node_has_error(root) ? 1 : 0;
    if (o.strict && has_error) {
        ts_tree_delete(tree);
        qcache_release(qe);
        RP_THROW(ctx, "extractReferences: parse error(s) detected in %s source "
                      "(strict mode)", lang_name);
    }

    TSQueryCursor *cur = ts_query_cursor_new();
    set_cursor_range(cur, &o);
    ts_query_cursor_exec(cur, q, root);

    /* Collect, then sort by reference node and pattern so that a node
     * matched by several patterns is reported once, by the first. */
    ref_hit_t *hits = NULL;
    size_t nh = 0, cap = 0;
    TSQueryMatch m;

    while (ts_query_cursor_next_match(cur, &m)) {
        ref_hit_t h;
        memset(&h, 0, sizeof(h));
        for (uint16_t i = 0; i < m.capture_count; i++) {
            uint32_t cl;
            const char *cn = ts_query_capture_name_for_id(q, m.captures[i].index, &cl);
            if (cl == 4 && !memcmp(cn, "name", 4)) h.name = ref_name_node(m.captures[i].node);
            else if (cl > 4 && !memcmp(cn, "ref.", 4)) {
                h.ref = m.captures[i].node;
                h.kind = cn + 4;     /* tree-sitter NUL-terminates names */
            }
        }
        if (ts_node_is_null(h.name) || ts_node_is_null(h.ref)) continue;
        if (ps->n && !preds_pass(q, ps, &m, src, &sc)) continue;
        if (want) {
            uint32_t ns = ts_node_start_byte(h.name), ne = ts_node_end_byte(h.name);
            if (!((duk_size_t)(ne - ns) == want_len && !memcmp(src + ns, want, want_len)))
                continue;
        }
        h.pattern = m.pattern_index;
        if (nh == cap) {
            size_t ncap = cap ? cap * 2 : 256;
            ref_hit_t *nhits = realloc(hits, ncap * sizeof(ref_hit_t));
            if (!nhits) {
                free(hits);
                free(sc.buf);
                ts_query_cursor_delete(cur);
                ts_tree_delete(tree);
                qcache_release(qe);
                RP_THROW(ctx, "extractReferences: out of memory");
            }
            hits = nhits;
            cap = ncap;
        }
        hits[nh++] = h;
    }
    if (nh > 1) qsort(hits, nh, sizeof(ref_hit_t), cmp_ref_hit);

    duk_idx_t obj = duk_push_object(ctx);
    duk_idx_t arr = duk_push_array(ctx);
    duk_uarridx_t nr = 0;
    int truncated = 0;

    for (size_t hi = 0; hi < nh; hi++) {
        if (hi && ts_node_start_byte(hits[hi].ref) == ts_node_start_byte(hits[hi - 1].ref) &&
                  ts_node_end_byte(hits[hi].ref) == ts_node_end_byte(hits[hi - 1].ref))
            continue;
        if (o.limit && nr >= o.limit) { truncated = 1; break; }
        TSNode name_n = hits[hi].name, ref_n = hits[hi].ref;
        const char *kind = hits[hi].kind;
        uint32_t ns = ts_node_start_byte(name_n);

        duk_idx_t ro = duk_push_object(ctx);
        push_node_text(ctx, src, name_n);
        duk_put_prop_string(ctx, ro, "name");
        /* kind is the capture suffix, NUL-terminated by tree-sitter */
        duk_push_string(ctx, kind);
        duk_put_prop_string(ctx, ro, "kind");
        TSPoint p = ts_node_start_point(name_n);
        duk_push_uint(ctx, p.row + 1);    duk_put_prop_string(ctx, ro, "line");
        duk_push_uint(ctx, p.column + 1); duk_put_prop_string(ctx, ro, "column");
        push_line_context(ctx, src, src_sz, ns);
        duk_put_prop_string(ctx, ro, "context");

        TSNode sym, sym_name;
        const char *sym_kind;
        if (enclosing_symbol(lang, ref_n, &sym, &sym_name, &sym_kind)) {
            if (!ts_node_is_null(sym_name)) push_node_text(ctx, src, sym_name);
            else duk_push_string(ctx, "(anonymous)");
            duk_put_prop_string(ctx, ro, "caller");
            duk_push_string(ctx, sym_kind);
            duk_put_prop_string(ctx, ro, "callerKind");
            duk_push_uint(ctx, ts_node_start_point(sym).row + 1);
            duk_put_prop_string(ctx, ro, "callerLine");
        } else {
            duk_push_null(ctx);
            duk_put_prop_string(ctx, ro, "caller");
        }
        duk_put_prop_index(ctx, arr, nr++);
    }
    duk_put_prop_string(ctx, obj, "references");
    duk_push_boolean(ctx, has_error);
    duk_put_prop_string(ctx, obj, "hasErrors");
    duk_push_boolean(ctx, truncated);
    duk_put_prop_string(ctx, obj, "truncated");

    free(hits);
    free(sc.buf);
    ts_query_cursor_delete(cur);
    ts_tree_delete(tree);
    qcache_release(qe);
    return 1;
}

/* ts.grammarInfo(language) -> {nodeTypes:[...], fields:[...]} */
static duk_ret_t es_grammarInfo(duk_context *ctx)
{
    const char *lang_name = REQUIRE_STRING(ctx, 0,
        "grammarInfo: argument must be the language name");
    const lang_def_t *lang = find_language(lang_name);
    if (!lang)
        RP_THROW(ctx, "grammarInfo: unsupported language '%s'", lang_name);
    const TSLanguage *l = lang->get_language();

    duk_push_object(ctx);
    duk_push_object(ctx);       /* name set, for de-duplication */
    duk_idx_t seen = duk_get_top_index(ctx);
    duk_idx_t arr = duk_push_array(ctx);
    duk_uarridx_t n = 0;
    uint32_t cnt = ts_language_symbol_count(l);
    for (uint32_t i = 0; i < cnt; i++) {
        if (ts_language_symbol_type(l, (TSSymbol)i) != TSSymbolTypeRegular) continue;
        const char *nm = ts_language_symbol_name(l, (TSSymbol)i);
        if (!nm || nm[0] == '_' || duk_has_prop_string(ctx, seen, nm)) continue;
        duk_push_true(ctx);
        duk_put_prop_string(ctx, seen, nm);
        duk_push_string(ctx, nm);
        duk_put_prop_index(ctx, arr, n++);
    }
    duk_put_prop_string(ctx, -3, "nodeTypes");
    duk_pop(ctx);               /* seen */

    arr = duk_push_array(ctx);
    n = 0;
    cnt = ts_language_field_count(l);
    for (uint32_t i = 1; i <= cnt; i++) {
        const char *nm = ts_language_field_name_for_id(l, (TSFieldId)i);
        if (!nm) continue;
        duk_push_string(ctx, nm);
        duk_put_prop_index(ctx, arr, n++);
    }
    duk_put_prop_string(ctx, -2, "fields");
    return 1;
}

/* **************************************************
   Initialize module
   ************************************************** */
duk_ret_t duk_open_module(duk_context *ctx)
{
    /* the query cache's fork handlers must outlive any dlclose */
    rp_module_no_unload();
    pthread_once(&qcache_once, qcache_init);

    duk_push_object(ctx);

    /* extractSymbols(source, language [, opts]) — three args, opts
     * optional. Returns {symbols, hasErrors}. */
    duk_push_c_function(ctx, es_extractSymbols, 3);
    duk_put_prop_string(ctx, -2, "extractSymbols");

    /* parse(source, language [, opts]) — returns the root node as a
     * nested plain-object tree. See push_node_tree above for the
     * per-node shape. */
    duk_push_c_function(ctx, es_parse, 3);
    duk_put_prop_string(ctx, -2, "parse");

    duk_push_c_function(ctx, es_query, 4);
    duk_put_prop_string(ctx, -2, "query");

    duk_push_c_function(ctx, es_extractReferences, 3);
    duk_put_prop_string(ctx, -2, "extractReferences");

    duk_push_c_function(ctx, es_grammarInfo, 1);
    duk_put_prop_string(ctx, -2, "grammarInfo");

    /* languages with built-in extractReferences patterns */
    duk_idx_t arr_refs = duk_push_array(ctx);
    for (int i = 0; REF_DEFS[i].lang; i++) {
        duk_push_string(ctx, REF_DEFS[i].lang);
        duk_put_prop_index(ctx, arr_refs, (duk_uarridx_t)i);
    }
    duk_put_prop_string(ctx, -2, "referenceLanguages");

    /* .languages — ALL bundled grammars. parse() works for every
     * name in this list. extractSymbols works for the subset whose
     * LANGUAGES[] entry has a non-empty fn_node_types list; for
     * the rest (currently yaml, toml, markdown, markdown_inline,
     * elixir) it throws a "bundled but not exposed for symbol
     * extraction — use parse() instead" error. */
    duk_idx_t arr_langs = duk_push_array(ctx);
    for (int i = 0; LANGUAGES[i].name; i++) {
        duk_push_string(ctx, LANGUAGES[i].name);
        duk_put_prop_index(ctx, arr_langs, (duk_uarridx_t)i);
    }
    duk_put_prop_string(ctx, -2, "languages");

    return 1;
}
