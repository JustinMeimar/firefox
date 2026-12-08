// |jit-test| --ion-offthread-compile=off; --baseline-cache
gczeal(6, 1)
a = [].values().drop(1).next()

