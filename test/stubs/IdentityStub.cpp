// Stands in for src/Identity.cpp in native tests of Mesh: the Ed25519 code is not built there, and no test signs anything.
#include "Identity.h"

namespace mesh {

Identity::Identity() { memset(pub_key, 0, sizeof(pub_key)); }
bool Identity::verify(const uint8_t*, const uint8_t*, int) const { return false; }
LocalIdentity::LocalIdentity() { memset(prv_key, 0, sizeof(prv_key)); }
void LocalIdentity::sign(uint8_t* sig, const uint8_t*, int) const { memset(sig, 0, SIGNATURE_SIZE); }
void LocalIdentity::calcSharedSecret(uint8_t* secret, const uint8_t*) const { memset(secret, 0, PUB_KEY_SIZE); }

}
