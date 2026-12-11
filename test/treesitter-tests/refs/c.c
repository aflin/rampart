/* reference fixture */
struct ops { int (*fp)(int); };

int caller_fn(struct ops *p, struct ops s)
{
    alpha(1);
    p->fp(2);
    s.fp(3);
    return delta(epsilon(4));
}
