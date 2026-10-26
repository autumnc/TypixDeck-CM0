#pragma once

// Minimal SHA-1 (FIPS 180-1). EPUB font obfuscation (IDPF "embedding" and
// Adobe's PDF/enc#RC) keys off the book's dc:identifier, which the catalog
// builder hashes once per book -- vendoring mbedtls for one call is not worth
// its footprint, so this lives here.

#include <stddef.h>
#include <stdint.h>

namespace freeink {
namespace book {

// Writes 20 bytes of digest to `out`.
void sha1(const void* data, size_t len, uint8_t out[20]);

}  // namespace book
}  // namespace freeink
