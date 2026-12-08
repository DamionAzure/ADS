/* abi_golden.h -- the ABI this source tree is SUPPOSED to have.
 *
 * tests/abi_layout_test.c compares these against what the build really
 * produces. Changing the shared-memory layout (any ADSRegionHeader member,
 * any struct a binding mirrors, any array-dimension constant) changes the
 * fingerprint, which fails that test until you:
 *   1. bump ADS_ABI_VERSION in src/ads_internal.h (with a note saying why),
 *   2. update both numbers here to what the failing test prints,
 *   3. tell the binding authors (ctypes mirrors, JNI structs, ...).
 * That is the point: the layout cannot change by accident, and cannot
 * change without the version number moving with it. */
#ifndef ABI_GOLDEN_H
#define ABI_GOLDEN_H
#define ABI_GOLDEN_VERSION      4u
#define ABI_GOLDEN_FINGERPRINT  0x0128d4700bce55a1ull
#define ABI_GOLDEN_EVENT_SIZE   552u
#define ABI_GOLDEN_MESSAGE_SIZE 128u   /* LP64 / LLP64 (value is a pointer) */
#endif
