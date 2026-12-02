// |jit-test| --baseline-eager; --baseline-offthread-compile=on; --baseline-mono-recompile=5; --ion-warmup-threshold=1000000
// Compiled with IC chains before its IC had a stub, then compiled monomorphic
// off thread and linked in place of that code at an interrupt that no frame of
// it runs during, and exits once its stub fails.
setInterruptCallback(() => true);
function f(o) {
  return o.x + 1;
}
var mono = {x: 1};
for (var i = 0; i < 100000; i++) {
  assertEq(f(mono), 2);
  if (i % 100 === 0) {
    interruptIf(true);
  }
}
assertEq(f({w: 0, x: 10}), 11);
