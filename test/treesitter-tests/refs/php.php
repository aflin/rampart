<?php
// reference fixture
function caller_fn($obj) {
    alpha(1);
    $obj->beta(2);
    $obj?->beta2(3);
    Gamma::create(4);
    $g = new Gamma(5);
    \Foo\bar(6);
    return delta(epsilon(7));
}
class Box {
    public function run() { $this->gamma(8); }
}
zeta(9);
