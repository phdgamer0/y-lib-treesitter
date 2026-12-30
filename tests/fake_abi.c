/* A fake grammar library: its language structure starts with the ABI version, which here is too new. */
#include <stdint.h>
static struct { uint32_t abi_version; uint32_t rest[64]; } fake = {99, {0}};
#ifdef _WIN32
__declspec(dllexport)
#endif
const void *tree_sitter_fake_abi(void) { return &fake; }
