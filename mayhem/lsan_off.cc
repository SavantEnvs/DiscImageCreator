// Leak detection off for every ASan-instrumented binary (SPEC §6.2 item 15); ASan/UBSan stay on.
extern "C" int __lsan_is_turned_off() { return 1; }
