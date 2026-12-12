// Regions whose ICs get stubs calling setters become generic, and frames
// reaching them continue in the Baseline Interpreter until the script is
// compiled again.
function f(o, v) {
  o.x = v;
  return o.y + v * 2;
}
var plain = {x: 0, y: 1};
for (var i = 0; i < 300; i++) {
  assertEq(f(plain, i), 1 + i * 2);
}
var set = 0;
var withSetter = {y: 2, set x(v) { set = v; }};
for (var i = 0; i < 3000; i++) {
  var o = i % 2 ? withSetter : plain;
  assertEq(f(o, i), o.y + i * 2);
  if (i % 2) {
    assertEq(set, i);
  } else {
    assertEq(plain.x, i);
  }
}

// Frames of a recursion still running the code when a region becomes
// generic.
function r(n, o, v) {
  o.x = v;
  var w = o.y + v;
  if (n > 0) {
    w += r(n - 1, n % 3 == 0 ? withSetter : plain, v + 1);
  }
  return w * 2 - o.y;
}
function rExpected(n, o, v) {
  var w = o.y + v;
  if (n > 0) {
    w += rExpected(n - 1, n % 3 == 0 ? withSetter : plain, v + 1);
  }
  return w * 2 - o.y;
}
for (var i = 0; i < 300; i++) {
  assertEq(r(5, plain, i), rExpected(5, plain, i));
}
for (var i = 0; i < 300; i++) {
  assertEq(r(30, plain, i), rExpected(30, plain, i));
}

// A loop whose frame stays in the code when a region in its body becomes
// generic.
function loop(objs, n) {
  var sum = 0;
  for (var i = 0; i < n; i++) {
    var o = objs[i % objs.length];
    o.x = i;
    sum += o.y + i * 2;
  }
  return sum;
}
function loopExpected(objs, n) {
  var sum = 0;
  for (var i = 0; i < n; i++) {
    sum += objs[i % objs.length].y + i * 2;
  }
  return sum;
}
var plain2 = {x: 0, y: 3};
assertEq(loop([plain2], 2000), loopExpected([plain2], 2000));
var objs = [plain2, {y: 4, set x(v) { set = v; }}];
assertEq(loop(objs, 2000), loopExpected(objs, 2000));
assertEq(set, 1999);
assertEq(loop(objs, 2000), loopExpected(objs, 2000));
