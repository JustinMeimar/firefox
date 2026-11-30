// Each load runs the same source in a new global. The first load gives f a
// monomorphic hint for its monomorphic IC, though the IC of o.x is not, so
// later loads compile it with both. The third load makes the monomorphic code
// fail.
var src = `
function f(o, p) { return o.x + p.y; }
var a = { x: 1 };
var b = { w: 0, x: 2 };
var p = { y: 10 };
for (var i = 0; i < 30; i++) {
  assertEq(f(i & 1 ? a : b, p), (i & 1 ? 1 : 2) + 10);
}
if (failMono) {
  assertEq(f(a, { z: 0, y: 20 }), 21);
}
`;
for (var n = 0; n < 4; n++) {
  var g = newGlobal({ sameZoneAs: this });
  g.assertEq = assertEq;
  g.failMono = n == 2;
  g.evaluate(src, { fileName: "mono-baseline-ion-mixed-hints.js" });
}
