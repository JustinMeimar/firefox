// |jit-test| --baseline-offthread-compile=on; --baseline-mono-hinted-recompile=30; --ion-warmup-threshold=100000
// Each load runs the same source in a new global. The first load gives f a
// monomorphic hint for its monomorphic ICs, though the IC of q.w is not. Later
// loads compile f eagerly with IC chains, then monomorphic off thread with
// both kinds of ICs, linked at an interrupt that no frame of f runs during.
// The third load makes the monomorphic code fail. Calls to f go through a
// polymorphic call so that trial inlining leaves f its own ICs.
var src = `
function f(o, q) { return o.x + o.y + q.w; }
function g(o, q) { return 3 + q.w; }
var fns = [f, g];
var o = { x: 1, y: 2 };
var a = { w: 10 };
var b = { v: 0, w: 20 };
for (var i = 0; i < 300; i++) {
  assertEq(fns[(i >> 1) & 1](o, i & 1 ? a : b), 3 + (i & 1 ? 10 : 20));
  if (i % 10 === 0) {
    interruptIf(true);
  }
}
if (failMono) {
  assertEq(f({ z: 0, x: 1, y: 2 }, a), 13);
}
`;
setInterruptCallback(() => true);
for (var n = 0; n < 4; n++) {
  var g = newGlobal({ sameZoneAs: this });
  g.assertEq = assertEq;
  g.interruptIf = interruptIf;
  g.failMono = n == 2;
  g.evaluate(src, {
    fileName: "mono-baseline-ion-hinted-recompile.js",
    eagerBaselineStrategy: "JitHints",
    forceFullParse: true,
  });
}
