# reference fixture
def caller_fn(obj)
  alpha(1)
  obj.beta(2)
  g = Gamma.new(3)
  delta(epsilon(4))
end

class Box
  def run
    gamma(5)
  end
end

zeta(6)
