Bridge state machine host-side smoke test extracted from main.c. Does not test the Waveshare BSP, hardware timing or full ESP-IDF compilation.

With clang installed, compile and run individually:

```sh
clang -std=gnu17 -DFAN_DRIVER_BRIDGE_MODE=1 bridge_state_smoke.c -o smoke_latched && ./smoke_latched
clang -std=gnu17 -DFAN_DRIVER_BRIDGE_MODE=2 bridge_state_smoke.c -o smoke_hold && ./smoke_hold
```

Expected for each: `state sequence OK`. Changes to main.c are not automatically propagated to this snapshot test; update the harness when modifying bridge code.
