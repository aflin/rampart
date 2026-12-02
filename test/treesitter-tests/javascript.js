/* javascript sample for rampart-treesitter tests.
 * Covers: function_declaration, class_declaration, method_definition. */

function add(a, b) {
    return a + b;
}

function noArgs() {
    return 42;
}

class Greeter {
    constructor(name) {
        this.name = name;
    }
    greet() {
        return "hi " + this.name;
    }
    farewell() {
        return "bye " + this.name;
    }
}

class FancyGreeter extends Greeter {
    constructor(name, suffix) {
        super(name);
        this.suffix = suffix;
    }
    greet() {
        return super.greet() + " " + this.suffix;
    }
}

/* Function expressions and arrows held in a variable are symbols, named
 * by the variable (as in tree-sitter tags.scm). */
var anon = function() { return 1; };
var arrow = (x) => x * 2;

function topLevelLast(x) { return x; }
