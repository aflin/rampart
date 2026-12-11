-- reference fixture
function caller_fn(obj)
  alpha(1)
  obj.beta(2)
  obj:gamma(3)
  return delta(epsilon(4))
end

local function helper()
  inner(5)
end

zeta(6)
