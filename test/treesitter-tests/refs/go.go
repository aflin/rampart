// reference fixture
package main

func callerFn(obj Thing) int {
	alpha(1)
	obj.Beta(2)
	fmt.Println(3)
	return delta(epsilon(4))
}

func (b *Box) Run() {
	b.gamma(5)
}
