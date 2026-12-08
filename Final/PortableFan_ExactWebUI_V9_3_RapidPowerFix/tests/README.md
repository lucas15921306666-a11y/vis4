# V9.3 pure C driver bridge smoke tests

This test file contains the MOSFET bridge state-machine section extracted verbatim from `main/main.c` plus mocked GPIO. Tested with GCC, not an ESP-IDF build.

```bash
gcc -std=gnu17 -Wall -Wextra -Werror -Wno-unused-variable tests/bridge_state_smoke.c -o smoke_latched && ./smoke_latched
gcc -std=gnu17 -Wall -Wextra -Werror -Wno-unused-variable -Wno-unused-function -DTEST_NATIVE tests/bridge_state_smoke.c -o smoke_native && ./smoke_native
```

Checks quick accidental press suppression; atomic start double-click; release while starting; serialized queued stop during rapid re-press; stop guard; 5-second wake; mode cycling; native hold release. No hardware speed feedback.
