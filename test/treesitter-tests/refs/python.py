# reference fixture
def caller_fn(obj):
    alpha(1)
    obj.beta(2)
    return delta(epsilon(4))

class Box:
    def run(self):
        self.gamma(5)

@decor(6)
def decorated():
    pass

zeta(7)
