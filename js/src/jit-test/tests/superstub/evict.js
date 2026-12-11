// Regions meeting new stubs in phases evict old SuperStubs, and those meeting
// too many in turn give up on SuperStubs.
function f(o) {
  return o.x + o.y * 2;
}
function make(i) {
  var o = {};
  o["p" + i] = 0;
  o.x = i;
  o.y = 1;
  return o;
}
for (var phase = 0; phase < 4; phase++) {
  var objs = [];
  for (var i = 0; i < 6; i++) {
    objs.push(make(phase * 6 + i));
  }
  for (var i = 0; i < 3000; i++) {
    var o = objs[i % (phase + 1)];
    assertEq(f(o), o.x + 2);
  }
}
for (var i = 0; i < 5000; i++) {
  var o = make(100 + (i % 40));
  assertEq(f(o), o.x + 2);
  if (i % 1000 == 0) {
    gc();
  }
}

// Nine pairs of shapes in turn, more than a chain holds.
function g(a, b) {
  return a.x + b.y;
}
var as = [{x: 1}, {q: 0, x: 1}, {r: 0, x: 1}];
var bs = [{y: 2}, {q: 0, y: 2}, {r: 0, y: 2}];
for (var i = 0; i < 300; i++) {
  assertEq(g(as[0], bs[0]), 3);
}
for (var i = 0; i < 3000; i++) {
  assertEq(g(as[i % 3], bs[((i / 3) | 0) % 3]), 3);
}
