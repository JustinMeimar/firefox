// A region whose ICs keep meeting new shapes grows its chain.
function f(o) {
  return o.x + o.y * 2;
}
var objs = [];
for (var i = 0; i < 8; i++) {
  var o = {};
  o["p" + i] = i;
  o.x = i;
  o.y = 1;
  objs.push(o);
}
for (var i = 0; i < 300; i++) {
  assertEq(f(objs[0]), 2);
}
for (var j = 0; j < 100; j++) {
  for (var i = 0; i < objs.length; i++) {
    assertEq(f(objs[i]), i + 2);
  }
}
