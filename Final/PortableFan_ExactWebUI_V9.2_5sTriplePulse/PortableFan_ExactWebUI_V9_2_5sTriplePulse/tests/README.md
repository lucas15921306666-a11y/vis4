Host C smoke test uses the actual MOSFET bridge section from main.c, plus mocked GPIO. Set to 5000ms sleep assumption.

```sh
gcc -std=gnu17 -DFAN_DRIVER_BRIDGE_MODE=1 tests/bridge_state_smoke.c -o smoke_latched && ./smoke_latched
gcc -std=gnu17 -DFAN_DRIVER_BRIDGE_MODE=2 tests/bridge_state_smoke.c -o smoke_native && ./smoke_native
```

Checks first press 3 pulses, <5s 2 pulses, >5s 3 pulses, release during wake cancels remaining, and native hold. Not a real ESP-IDF build/hardware verification.
