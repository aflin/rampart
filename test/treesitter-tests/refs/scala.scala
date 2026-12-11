// reference fixture
object App {
  def callerFn(obj: Thing): Int = {
    alpha(1)
    obj.beta(2)
    val g = new Gamma(3)
    delta(epsilon(4))
  }
}
