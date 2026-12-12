// Arithmetic parts returning int32 values stored as doubles hand them on as
// int32 values, as the VM does, so later int32 parts take them.
function f(d) {
  return ((((Math.imul(d, d) | 0) >>> 0) % 6714) >>> 0) & 255;
}
function g(x) {
  return ((x * 0.5) | 0) + ((x / 2) >>> 0);
}
var sf = 0, sg = 0;
for (var d = 0; d < 20000; d++) {
  sf += f(d);
  sg += g(d * 2);
}
assertEq(sf, 2519594);
assertEq(sg, 399980000);
assertEq(f(-0) === 0, true);
var negZero = -0;
assertEq(Object.is(negZero % 5, -0), true);
