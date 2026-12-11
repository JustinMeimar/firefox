// An op of the region throws while the SuperFallback runs it.
function f(o) {
  return o.a.b + o.c;
}
var o = {a: {b: 1}, c: 2};
for (var i = 0; i < 300; i++) {
  assertEq(f(o), 3);
}
var caught = 0;
for (var i = 0; i < 50; i++) {
  try {
    f({a: undefined, c: 2});
  } catch (e) {
    assertEq(e instanceof TypeError, true);
    caught++;
  }
  assertEq(f(o), 3);
}
assertEq(caught, 50);

function g(o, k) {
  var x;
  try {
    x = o.p.q * k;
  } catch (e) {
    x = -1;
  }
  return x;
}
for (var i = 0; i < 300; i++) {
  assertEq(g({p: {q: 2}}, 3), 6);
}
assertEq(g({p: null}, 3), -1);
assertEq(g({p: {q: 2}}, 3), 6);
