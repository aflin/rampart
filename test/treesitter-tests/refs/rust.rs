// reference fixture
fn caller_fn(obj: &Thing) -> i32 {
    alpha(1);
    obj.beta(2);
    Gamma::new(3);
    println!("{}", 4);
    let v: Vec<i32> = collect_all::<i32>(5);
    delta(epsilon(6))
}

impl Box {
    fn run(&self) { self.gamma(7); }
}
