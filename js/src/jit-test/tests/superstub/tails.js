// SuperStubs failing after a write jump to tails, which take the stack the
// failure wrote to the frame.
function g(s, o, v) {
  s.x = v;
  var u = 5 + o.y * 2;
  var w = v - (o.y + u);
  return u * 3 + w;
}
function expected(o, v) {
  return (5 + o.y * 2) * 3 + v - (o.y + 5 + o.y * 2);
}

var s = {x: 0};
var o1 = {x: 0, y: 1};
var o2 = {y: 2, x: 0};
var o3 = {z: 0, x: 0, y: 3};
for (var i = 0; i < 300; i++) {
  assertEq(g(s, o1, i), expected(o1, i));
}
for (var i = 0; i < 3000; i++) {
  var o = i % 3 == 0 ? o1 : i % 3 == 1 ? o2 : o3;
  assertEq(g(s, o, i), expected(o, i));
  assertEq(s.x, i);
}

// Tails of tails, each IC after the store meeting new types in turn.
function h(p, a, b, c) {
  p.x = a;
  return (a + b) + "," + (b * c) + "," + (c - a);
}
var p = {x: 0};
for (var i = 0; i < 300; i++) {
  assertEq(h(p, i, 2, 3), (i + 2) + "," + 6 + "," + (3 - i));
}
var vals = [1, 1.5, "s", true];
for (var i = 0; i < 2000; i++) {
  var a = vals[i % 4], b = vals[(i >> 2) % 4], c = vals[(i >> 4) % 4];
  assertEq(h(p, a, b, c), (a + b) + "," + (b * c) + "," + (c - a));
  assertEq(p.x, a);
}

// More shapes than a region's tails can take, with GCs collecting some.
function k(s, o, v) {
  s.x = v;
  return o.y + o.z;
}
for (var i = 0; i < 300; i++) {
  assertEq(k(s, {y: 1, z: 2}, i), 3);
}
for (var i = 0; i < 2000; i++) {
  var o = {};
  o["p" + (i % 20)] = 0;
  o.y = i;
  o.z = 1;
  assertEq(k(s, o, i), i + 1);
  assertEq(s.x, i);
  if (i % 250 == 0) {
    gc();
  }
}
