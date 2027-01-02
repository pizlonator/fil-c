// Replacing an escaping parameter's alloca must not mark a later alloca
// as always live if the compiler reuses the instruction's address.
extern void write_int(int *);

int first(int x) {
  write_int(&x);
  return x;
}

int second(void) {
  int a, b;
  write_int(&a);
  int t = a;
  write_int(&b);
  return t + b;
}
