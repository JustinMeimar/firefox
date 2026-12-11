// Regions with stack shuffles, constants and compound assignment.
function f(o, i) {
  o.n += i;
  o.m = o.n * 2 + 1;
  return o.m - o.n;
}
var o = {n: 0, m: 0};
var expectedN = 0;
for (var i = 0; i < 300; i++) {
  expectedN += i;
  assertEq(f(o, i), expectedN + 1);
}
var o2 = {m: 0, n: 0.5};
assertEq(f(o2, 1), 2.5);

function g(a, i) {
  a[i] = a[i - 1] + a[i - 2];
  return a[i];
}
var fib = [0, 1];
for (var i = 2; i < 70; i++) {
  g(fib, i);
}
assertEq(fib[10], 55);
assertEq(fib[69], 117669030460994);
