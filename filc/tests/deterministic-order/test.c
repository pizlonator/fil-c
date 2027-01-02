// Exercise checks on several pointers, combined debug locations and escaping locals.
extern void escape(unsigned *, unsigned *, unsigned *, unsigned *);

unsigned test(unsigned *a, unsigned *b, unsigned *c, unsigned *d, int flag) {
  unsigned w = a[0] + a[1];
  unsigned x = b[0] + b[1];
  unsigned y = c[0] + c[1];
  unsigned z = d[0] + d[1];
  if (flag)
    escape(&w, &x, &y, &z);
  return w + x + y + z;
}
