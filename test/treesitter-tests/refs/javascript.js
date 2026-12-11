// reference fixture
function caller_fn(obj) {
    alpha(1);
    obj.beta(2);
    var g = new Gamma(3);
    return delta(epsilon(4));
}
class Box {
    run() { this.gamma(5); }
}
var o = {
    meth() { inner(6); }
};
function* gen() { yield step(7); }
zeta(8);
