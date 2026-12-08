// |jit-test| --baseline-cache; --blinterp-eager; --baseline-warmup-threshold=1
gczeal(14);
a = new Set();
for (b of a) 30;