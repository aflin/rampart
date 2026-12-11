// reference fixture
func callerFn(obj: Thing) -> Int {
    alpha(1)
    obj.beta(2)
    let g = Gamma(x: 3)
    return delta(epsilon(4))
}

class Box {
    func run() { gamma(5) }
}
