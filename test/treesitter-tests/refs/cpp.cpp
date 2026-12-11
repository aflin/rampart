// reference fixture
class Box {
public:
    int run(Box *b) {
        alpha(1);
        b->beta(2);
        ns::helper(3);
        std::chrono::steady_clock::now();
        Gamma *g = new Gamma(4);
        Widget w(5, 6);
        int n = static_cast<int>(7.0);
        return delta(epsilon(8));
    }
    ~Box() { cleanup(); }
};
