// GCs while the SuperFallback runs a region.
gczeal(2, 1);
function f(o, s) {
  var t = o.name + s;
  return t + o.name.length;
}
var o = {name: "abc"};
for (var i = 0; i < 200; i++) {
  assertEq(f(o, "x"), "abcx3");
}
var o2 = {other: 1, name: "de"};
for (var i = 0; i < 50; i++) {
  assertEq(f(o2, "y"), "dey2");
  assertEq(f(o, "x"), "abcx3");
}
gczeal(0);
