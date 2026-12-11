// A region of four ICs whose stubs fail one at a time after it warmed up.
function f(o, p) {
  return o.a * p.b + o.c - p.d;
}

var o = {a: 2, c: 5};
var p = {b: 3, d: 1};
for (var i = 0; i < 300; i++) {
  assertEq(f(o, p), 10);
}

// Each object fails a different IC of the region.
var cases = [
  [{c: 5, a: 2}, p, 10],
  [o, {d: 1, b: 3}, 10],
  [{a: 2.5, c: 5}, p, 11.5],
  [o, {b: 3, d: "x"}, NaN],
  [{a: "2", c: 5}, p, 10],
];
for (var j = 0; j < 50; j++) {
  for (var [x, y, expected] of cases) {
    var r = f(x, y);
    if (Number.isNaN(expected)) {
      assertEq(Number.isNaN(r), true);
    } else {
      assertEq(r, expected);
    }
  }
  assertEq(f(o, p), 10);
}
