// reference fixture
int callerFn(Thing obj) {
  alpha(1);
  obj.beta(2);
  var g = Gamma(3);
  return delta(epsilon(4));
}

class Box {
  void run() {
    gamma(5);
  }
}
