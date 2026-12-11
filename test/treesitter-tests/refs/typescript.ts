// reference fixture
function caller_fn(obj: Thing): number {
    alpha(1);
    obj.beta(2);
    const g: Gamma = new Gamma(3);
    return delta(epsilon(4));
}
class Box {
    run(): void { this.gamma(5); }
}
zeta(8);
