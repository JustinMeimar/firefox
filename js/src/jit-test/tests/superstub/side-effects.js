// Stores and local writes the region did before an IC failed stay done.
function g(o, v) {
  var t = v + 1;
  o.x = t;
  var u = o.y * 2;
  return t + u;
}

var o = {x: 0, y: 1};
for (var i = 0; i < 300; i++) {
  assertEq(g(o, i), i + 1 + 2);
  assertEq(o.x, i + 1);
}

var o2 = {x: 0, z: 1, y: 3};
for (var i = 0; i < 100; i++) {
  assertEq(g(o2, i), i + 1 + 6);
  assertEq(o2.x, i + 1);
  assertEq(g(o, i), i + 1 + 2);
}

// A store to a frame local before a failing IC.
function h(a, b) {
  var s = a.p;
  s = s + b.q;
  var w = a.p * b.q;
  return [s, w];
}
var a = {p: 3}, b = {q: 4};
for (var i = 0; i < 300; i++) {
  assertEq(h(a, b).join(), "7,12");
}
assertEq(h(a, {q: "4"}).join(), "34,12");
assertEq(h({p: 1.5}, b).join(), "5.5,6");
