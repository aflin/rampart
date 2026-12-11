// reference fixture
fun callerFn(obj: Thing): Int {
    alpha(1)
    obj.beta(2)
    val g = Gamma(3)
    return delta(epsilon(4))
}

class Box {
    fun run() { gamma(5) }
}
