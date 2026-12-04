// SPDX-License-Identifier: BSD-2-Clause-Patent
// Board-specific OPD2404 SoftwareAES provider (derived from UniXNU drivers/SoftwareAES/NativeAES.cpp).
// Preserves the exact IOAESAccelerator ABI, NIST SP800-38A known-answer test, NativeAESSoftwareKeysOnly
// property, and AppleImage4 0x8a4 nonce entanglement key derivation, while adding:
//  1) AES-ECB encrypt/decrypt (IOAESOperation 2 and 3) used by FairPlayIOKit;
//  2) Per-device UID0 (0x7d0) and the 12 UID0-derived local special keys from 26C5035r's
//     AppleS8000AES/IOCryptoAcceleratorFamily table (0x835, 0x839..0x83d, 0x899, 0x89b..0x89d,
//     0x8a0, 0x8a3, plus unchanged 0x8a4), deterministically derived from /chosen/unique-chip-id.
// GID keys (0x3e8/0x3e9, 0x8a1) and UID1 (0x7d1 = 2001) remain unsupported.
#include "OriginalAESABI.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/crypto/aes.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wextern-c-compat"
#include <libkern/crypto/crypto_internal.h>
#pragma clang diagnostic pop
#include <corecrypto/cc.h>
#include <kern/task.h>
#include <libkern/crypto/sha2.h>
#include <IOKit/IODeviceTreeSupport.h>

extern "C" {
volatile uint32_t native_aes_kat_status = 0;
volatile uint32_t native_aes_registered = 0;
volatile uint32_t native_aes_interface_status = 0;
volatile uint32_t native_aes_completed = 0;
volatile uint32_t native_aes_unsupported_key = 0;
volatile uint32_t native_aes_nonce_key_uses = 0;
volatile uint32_t native_aes_uid_key_uses = 0;
volatile uint64_t native_aes_bytes = 0, native_aes_ticks = 0;
}

enum : uint32_t {
  kUid0Selector = 0x7d0,
  kKeybagUidSelector = 0x835,
  kNonceEntangleSelector = 0x8a4,
};

enum : unsigned {
  kOpCbcEncrypt = 0,
  kOpCbcDecrypt = 1,
  kOpEcbEncrypt = 2,
  kOpEcbDecrypt = 3,
};

struct UidDerivedRecipe {
  uint32_t selector;
  unsigned char salt[16];
};

// Exact UID0-derived special key table from macOS 27.3 (26C5035r) AppleS8000AES.__DATA
// (excluding 0x8a1 whose parent is GID1 and 0x8a4 which keeps UniXNU's exact SHA-256 label).
static const UidDerivedRecipe kUidRecipes[] = {
  { 0x899, {0xd1,0xe8,0xfc,0xb5,0x39,0x37,0xbf,0x8d,0xef,0xc7,0x4c,0xd1,0xd0,0xf1,0xd4,0xb0} },
  { 0x89c, {0x00,0xb4,0x40,0x71,0xa8,0xa1,0xf3,0xcf,0xd9,0x2f,0x9b,0xff,0xfb,0x75,0xdd,0xfc} },
  { 0x89b, {0x18,0x3e,0x99,0x67,0x6b,0xb0,0x3c,0x54,0x6f,0xa4,0x68,0xf5,0x1c,0x0c,0xbd,0x49} },
  { 0x839, {0x24,0xb6,0x5b,0xc5,0x8f,0xdd,0xdc,0xdc,0x98,0x54,0x8b,0x6c,0x3e,0xe7,0x84,0x4d} },
  { 0x89d, {0x34,0x9f,0xc2,0xd8,0xa6,0xfb,0x8a,0x2c,0x29,0x03,0x7c,0xb4,0xac,0xda,0x23,0xad} },
  { 0x8a0, {0xd1,0xb4,0x99,0xc5,0x39,0xa1,0x3c,0xdc,0x98,0xa4,0x9b,0xd1,0x3e,0x0c,0xdd,0xb0} },
  { 0x83a, {0xcb,0x10,0xab,0xdb,0x8a,0xc9,0xec,0x63,0xdb,0x28,0xc2,0xb4,0xa9,0xd6,0x0e,0x06} },
  { 0x83b, {0x7d,0xa7,0xd0,0x87,0x90,0xfe,0x1e,0x17,0xc6,0x2d,0x3e,0xb8,0x1f,0xd8,0x94,0x2d} },
  { 0x8a3, {0x56,0x82,0x41,0x65,0x65,0x51,0xe0,0xcd,0xf5,0x6f,0xf8,0x4c,0xc1,0x1a,0x79,0xef} },
  { 0x83c, {0xb2,0xc2,0x4a,0xd3,0x5d,0xf0,0x4b,0xd8,0xa0,0x33,0x74,0x54,0xc4,0xe6,0x4e,0x64} },
  { 0x83d, {0xda,0xb5,0x44,0x5e,0xc2,0xde,0xd4,0xfc,0x40,0x89,0x0f,0x95,0xea,0x86,0xdf,0xcc} },
};

static bool readUniqueChipId(uint64_t *outChip)
{
  uint64_t chip = 0;
  if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
    OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
    if (id && id->getLength() >= sizeof(chip)) memcpy(&chip, id->getBytesNoCopy(), sizeof(chip));
    chosen->release();
  }
  if (!chip) return false;
  *outChip = chip;
  return true;
}

static bool nonceEntangleKey(IOAESKeyData *out)
{
  uint64_t chip = 0;
  if (!readUniqueChipId(&chip)) return false;
  static const char label[] = "UniXNU software AES key 0x8a4";
  unsigned char digest[SHA256_DIGEST_LENGTH];
  SHA256_CTX context;
  SHA256_Init(&context);
  SHA256_Update(&context, label, sizeof(label));
  SHA256_Update(&context, &chip, sizeof(chip));
  SHA256_Final(digest, &context);
  memset(out, 0, sizeof(*out));
  out->bits = 128;
  memcpy(out->bytes, digest, 16);
  cc_clear(sizeof(digest), digest);
  return true;
}

static const UidDerivedRecipe *findUidRecipe(uint32_t selector)
{
  for (size_t i = 0; i < sizeof(kUidRecipes) / sizeof(kUidRecipes[0]); ++i) {
    if (kUidRecipes[i].selector == selector) return &kUidRecipes[i];
  }
  return nullptr;
}

static bool isUidDerivedSelector(uint32_t selector)
{
  selector &= 0x7fffffffU;
  return selector == kUid0Selector ||
         selector == kKeybagUidSelector ||
         selector == kNonceEntangleSelector ||
         findUidRecipe(selector) != nullptr;
}

static bool deriveUidLocalKey(uint32_t rawSelector, uint32_t requestedBits, IOAESKeyData *out)
{
  const uint32_t selector = rawSelector & 0x7fffffffU;
  if (selector == kNonceEntangleSelector) {
    if (requestedBits != 128) return false;
    return nonceEntangleKey(out);
  }
  uint64_t chip = 0;
  if (!readUniqueChipId(&chip)) return false;

  // Deterministic per-device UID0 root material derived from /chosen/unique-chip-id.
  static const char uidLabel[] = "OPD2404 software AES UID0";
  unsigned char uidDigest[SHA256_DIGEST_LENGTH];
  SHA256_CTX ctx;
  SHA256_Init(&ctx);
  SHA256_Update(&ctx, uidLabel, sizeof(uidLabel));
  SHA256_Update(&ctx, &chip, sizeof(chip));
  SHA256_Final(uidDigest, &ctx);

  memset(out, 0, sizeof(*out));
  if (selector == kUid0Selector) {
    uint32_t bits = requestedBits ? requestedBits : 128;
    if (bits != 128 && bits != 192 && bits != 256) {
      cc_clear(sizeof(uidDigest), uidDigest);
      return false;
    }
    out->bits = bits;
    memcpy(out->bytes, uidDigest, bits / 8);
    cc_clear(sizeof(uidDigest), uidDigest);
    return true;
  }

  if (selector == kKeybagUidSelector) {
    static const char kbLabel[] = "OPD2404 software AES key 0x835";
    unsigned char kbDigest[SHA256_DIGEST_LENGTH];
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, kbLabel, sizeof(kbLabel));
    SHA256_Update(&ctx, uidDigest, sizeof(uidDigest));
    SHA256_Final(kbDigest, &ctx);
    uint32_t bits = requestedBits ? requestedBits : 128;
    if (bits != 128 && bits != 192 && bits != 256) {
      cc_clear(sizeof(kbDigest), kbDigest);
      cc_clear(sizeof(uidDigest), uidDigest);
      return false;
    }
    out->bits = bits;
    memcpy(out->bytes, kbDigest, bits / 8);
    cc_clear(sizeof(kbDigest), kbDigest);
    cc_clear(sizeof(uidDigest), uidDigest);
    return true;
  }

  const UidDerivedRecipe *recipe = findUidRecipe(selector);
  if (!recipe) {
    cc_clear(sizeof(uidDigest), uidDigest);
    return false;
  }

  // Mirror IOAESAccelerator::createSpecialKeys(): AES-128-CBC(UID0, zeroIV, recipe->salt).
  aes_encrypt_ctx encCtx;
  unsigned char zeroIv[16] = {};
  unsigned char derived16[16] = {};
  int rc = aes_encrypt_key(uidDigest, 16, &encCtx);
  if (!rc) rc = aes_encrypt_cbc(recipe->salt, zeroIv, 1, derived16, &encCtx);
  cc_clear(sizeof(encCtx), &encCtx);
  cc_clear(sizeof(uidDigest), uidDigest);
  if (rc) {
    cc_clear(sizeof(derived16), derived16);
    return false;
  }
  out->bits = 128;
  memcpy(out->bytes, derived16, 16);
  cc_clear(sizeof(derived16), derived16);
  return true;
}

class NativeAES : public IOAESAccelerator {
  OSDeclareDefaultStructors(NativeAES)
public:
  bool start(IOService *) override;
  IOWorkLoop *getWorkLoop() const override { return IOService::getWorkLoop(); }
  IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *a, void *b, void *c, void *d) override {
    return IOService::callPlatformFunction(name, wait, a, b, c, d);
  }
  const char *getAlgorithmName() override { return "AES-CBC"; }
  bool isKeySupported(unsigned selector) override {
    return selector == 0 || isUidDerivedSelector(selector);
  }
  unsigned getSupportedOptions() override { return 1; }
  IOReturn performAES(void *, void *, task_t, unsigned long long, IOAESIV *,
                     IOAESOperation, IOAESKeyData *, IOAESCompletion, void *) override;
  IOReturn performAES(IOMemoryDescriptor *, IOMemoryDescriptor *, unsigned long long,
                     IOAESIV *, IOAESOperation, IOAESKeyData *, unsigned long long,
                     unsigned long long, IOAESCompletion, void *) override;
};
OSDefineMetaClassAndStructors(NativeAES, IOAESAccelerator)

// Supports AES-CBC (0/1) and AES-ECB (2/3) using XNU's registered corecrypto AES-CBC primitives.
static int runAesBlocks(const unsigned char *input, unsigned char *output, size_t bytes,
                        unsigned char iv[16], const IOAESKeyData &key, unsigned operation)
{
  union { aes_encrypt_ctx encrypt; aes_decrypt_ctx decrypt; } context;
  unsigned char nextIV[16];
  int result = 0;

  if (operation == kOpCbcDecrypt) {
    memcpy(nextIV, input + bytes - 16, 16);
    result = aes_decrypt_key(key.bytes, key.bits / 8, &context.decrypt);
    if (!result) result = aes_decrypt_cbc(input, iv, static_cast<unsigned>(bytes / 16), output, &context.decrypt);
    if (!result) memcpy(iv, nextIV, 16);
  } else if (operation == kOpCbcEncrypt) {
    result = aes_encrypt_key(key.bytes, key.bits / 8, &context.encrypt);
    if (!result) result = aes_encrypt_cbc(input, iv, static_cast<unsigned>(bytes / 16), output, &context.encrypt);
    if (!result) memcpy(iv, output + bytes - 16, 16);
  } else if (operation == kOpEcbEncrypt) {
    unsigned char zeroIv[16] = {};
    result = aes_encrypt_key(key.bytes, key.bits / 8, &context.encrypt);
    for (size_t off = 0; !result && off < bytes; off += 16) {
      result = aes_encrypt_cbc(input + off, zeroIv, 1, output + off, &context.encrypt);
    }
  } else if (operation == kOpEcbDecrypt) {
    unsigned char zeroIv[16] = {};
    result = aes_decrypt_key(key.bytes, key.bits / 8, &context.decrypt);
    for (size_t off = 0; !result && off < bytes; off += 16) {
      result = aes_decrypt_cbc(input + off, zeroIv, 1, output + off, &context.decrypt);
    }
  } else {
    result = -1;
  }
  cc_clear(sizeof(context), &context);
  cc_clear(sizeof(nextIV), nextIV);
  return result;
}

// NIST SP800-38A F.2.1/F.2.2, four CBC blocks, then split/in-place decryption.
static bool knownAnswerTest(NativeAES *provider)
{
  const unsigned char input[64] = {
    0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a,
    0xae,0x2d,0x8a,0x57,0x1e,0x03,0xac,0x9c,0x9e,0xb7,0x6f,0xac,0x45,0xaf,0x8e,0x51,
    0x30,0xc8,0x1c,0x46,0xa3,0x5c,0xe4,0x11,0xe5,0xfb,0xc1,0x19,0x1a,0x0a,0x52,0xef,
    0xf6,0x9f,0x24,0x45,0xdf,0x4f,0x9b,0x17,0xad,0x2b,0x41,0x7b,0xe6,0x6c,0x37,0x10};
  const unsigned char expected[64] = {
    0x76,0x49,0xab,0xac,0x81,0x19,0xb2,0x46,0xce,0xe9,0x8e,0x9b,0x12,0xe9,0x19,0x7d,
    0x50,0x86,0xcb,0x9b,0x50,0x72,0x19,0xee,0x95,0xdb,0x11,0x3a,0x91,0x76,0x78,0xb2,
    0x73,0xbe,0xd6,0xb8,0xe3,0xc1,0x74,0x3b,0x71,0x16,0xe6,0x9e,0x22,0x22,0x95,0x16,
    0x3f,0xf1,0xca,0xa1,0x68,0x1f,0xac,0x09,0x12,0x0e,0xca,0x30,0x75,0x86,0xe1,0xa7};
  IOAESKeyData key = {128, {0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,
                           0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c}, 0};
  unsigned char iv[16], output[64];
  for (unsigned i = 0; i < 16; ++i) iv[i] = static_cast<unsigned char>(i);
  bool result = !runAesBlocks(input, output, 64, iv, key, kOpCbcEncrypt) && !memcmp(output, expected, 64) &&
                !memcmp(iv, expected + 48, 16);
  for (unsigned i = 0; i < 16; ++i) iv[i] = static_cast<unsigned char>(i);
  result = result && !runAesBlocks(output, output, 16, iv, key, kOpCbcDecrypt) &&
           !runAesBlocks(output + 16, output + 16, 48, iv, key, kOpCbcDecrypt) && !memcmp(output, input, 64) &&
           !memcmp(iv, expected + 48, 16);
  const IOAESKeyData wideKeys[2] = {
    {192, {0x8e,0x73,0xb0,0xf7,0xda,0x0e,0x64,0x52,0xc8,0x10,0xf3,0x2b,0x80,0x90,0x79,0xe5,
           0x62,0xf8,0xea,0xd2,0x52,0x2c,0x6b,0x7b}, 0},
    {256, {0x60,0x3d,0xeb,0x10,0x15,0xca,0x71,0xbe,0x2b,0x73,0xae,0xf0,0x85,0x7d,0x77,0x81,
           0x1f,0x35,0x2c,0x07,0x3b,0x61,0x08,0xd7,0x2d,0x98,0x10,0xa3,0x09,0x14,0xdf,0xf4}, 0}};
  const unsigned char wideExpected[2][16] = {
    {0x4f,0x02,0x1d,0xb2,0x43,0xbc,0x63,0x3d,0x71,0x78,0x18,0x3a,0x9f,0xa0,0x71,0xe8},
    {0xf5,0x8c,0x4c,0x04,0xd6,0xe5,0xf1,0xba,0x77,0x9e,0xab,0xfb,0x5f,0x7b,0xfb,0xd6}};
  for (unsigned n = 0; n < 2; ++n) {
    for (unsigned i = 0; i < 16; ++i) iv[i] = static_cast<unsigned char>(i);
    result = result && !runAesBlocks(input, output, 16, iv, wideKeys[n], kOpCbcEncrypt) && !memcmp(output, wideExpected[n], 16);
    for (unsigned i = 0; i < 16; ++i) iv[i] = static_cast<unsigned char>(i);
    result = result && !runAesBlocks(output, output, 16, iv, wideKeys[n], kOpCbcDecrypt) && !memcmp(output, input, 16);
  }
  IOBufferMemoryDescriptor *source = IOBufferMemoryDescriptor::withCapacity(128, kIODirectionInOut);
  IOBufferMemoryDescriptor *destination = IOBufferMemoryDescriptor::withCapacity(128, kIODirectionInOut);
  IOAESIV publicIV;
  for (unsigned i = 0; i < 16; ++i) publicIV.bytes[i] = static_cast<unsigned char>(i);
  struct Completion { unsigned count; int status; } completion = {};
  auto callback = [](void *argument, int status) {
    Completion *state = static_cast<Completion *>(argument);
    state->count++;
    state->status = status;
  };
  bool interface = source && destination && source->writeBytes(16, input, 64) == 64 &&
    !provider->performAES(source, destination, 64, &publicIV, IOAESEncrypt, &key, 16, 32, callback, &completion) &&
    destination->readBytes(32, output, 64) == 64 && !memcmp(output, expected, 64) &&
    !memcmp(publicIV.bytes, expected + 48, 16) && completion.count == 1 && completion.status == 0;
  key.selector = 2001; // UID1 hardware-key selector, deliberately unsupported.
  interface = interface && provider->performAES(source, destination, 64, &publicIV,
    IOAESEncrypt, &key, 16, 32, callback, &completion) == kIOReturnUnsupported && completion.count == 1 &&
    destination->readBytes(32, output, 64) == 64 && !memcmp(output, expected, 64) &&
    !memcmp(publicIV.bytes, expected + 48, 16) && !provider->isKeySupported(key.selector);
  key.selector = 0;
  interface = interface && provider->performAES(source, destination, 64, &publicIV,
    IOAESEncrypt, &key, 16, 80, callback, &completion) == kIOReturnBadArgument && completion.count == 1;
  for (unsigned i = 0; i < 16; ++i) publicIV.bytes[i] = static_cast<unsigned char>(i);
  interface = interface && !provider->performAES(const_cast<unsigned char *>(input), output, kernel_task,
    64, &publicIV, IOAESEncrypt, &key, nullptr, nullptr) && !memcmp(output, expected, 64);
  for (unsigned i = 0; i < 16; ++i) publicIV.bytes[i] = static_cast<unsigned char>(i);
  interface = interface && !provider->performAES(output, output, kernel_task, 64, &publicIV,
    IOAESDecrypt, &key, nullptr, nullptr) && !memcmp(output, input, 64) && !memcmp(publicIV.bytes, expected + 48, 16);
  native_aes_interface_status = interface ? 1 : 2;
  if (source) source->release();
  if (destination) destination->release();
  result = result && interface;
  cc_clear(sizeof(key), &key);
  cc_clear(sizeof(output), output);
  return result;
}

class AppleDiagnosticDataAccess : public IOService {
  OSDeclareDefaultStructors(AppleDiagnosticDataAccess)
};
OSDefineMetaClassAndStructors(AppleDiagnosticDataAccess, IOService)

class AppleDiagnosticDataAccessReadOnly : public AppleDiagnosticDataAccess {
  OSDeclareDefaultStructors(AppleDiagnosticDataAccessReadOnly)
};
OSDefineMetaClassAndStructors(AppleDiagnosticDataAccessReadOnly, AppleDiagnosticDataAccess)

static void publishDiagnosticDataAccess(IOService *provider)
{
  AppleDiagnosticDataAccessReadOnly *diag = new AppleDiagnosticDataAccessReadOnly;
  if (!diag) return;
  if (!diag->init() || !diag->attach(provider)) {
    diag->release();
    return;
  }
  if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
    if (OSData *syscfg = OSDynamicCast(OSData, chosen->getProperty("syscfg-v2-data"))) {
      diag->setProperty("AppleDiagnosticDataSysCfg", syscfg);
    }
    chosen->release();
  }
  diag->setProperty("OPD2404DiagnosticDataReadOnly", true);
  diag->registerService();
  diag->release();
}

bool NativeAES::start(IOService *provider)
{
  if (!g_crypto_funcs || !g_crypto_funcs->ccaes_cbc_encrypt || !g_crypto_funcs->ccaes_cbc_decrypt ||
      !IOService::start(provider)) return false;
  native_aes_kat_status = knownAnswerTest(this) ? 1 : 2;
  if (native_aes_kat_status != 1) return false;
  setProperty("NativeAESSoftwareKeysOnly", true);
  setProperty("OPD2404UidDerivedKeys", true);
  publishDiagnosticDataAccess(provider);
  native_aes_registered = 1;
  registerService();
  return true;
}

IOReturn NativeAES::performAES(IOMemoryDescriptor *input, IOMemoryDescriptor *output,
                              unsigned long long bytes, IOAESIV *iv, IOAESOperation operation,
                              IOAESKeyData *key, unsigned long long inputOffset,
                              unsigned long long outputOffset, IOAESCompletion callback, void *refcon)
{
  const unsigned op = static_cast<unsigned>(operation);
  const bool isCbc = (op == kOpCbcEncrypt || op == kOpCbcDecrypt);
  const bool isEcb = (op == kOpEcbEncrypt || op == kOpEcbDecrypt);
  if (!input || !output || !key || (isCbc && !iv) || !bytes || (bytes & 15)) {
    return kIOReturnBadArgument;
  }
  if (!isCbc && !isEcb) {
    uint32_t cnt = __atomic_fetch_add(&native_aes_unsupported_key, 1, __ATOMIC_RELAXED);
    if (cnt < 16) {
      IOLog("NativeAES: unsupported op=%u sel=0x%x bits=%u bytes=%llu\n", op, key->selector, key->bits, bytes);
    }
    return kIOReturnUnsupported;
  }
  IOAESKeyData derived = {};
  if (key->selector != 0) {
    if (deriveUidLocalKey(key->selector, key->bits, &derived)) {
      if ((key->selector & 0x7fffffffU) == kNonceEntangleSelector) {
        __atomic_fetch_add(&native_aes_nonce_key_uses, 1, __ATOMIC_RELAXED);
      } else {
        __atomic_fetch_add(&native_aes_uid_key_uses, 1, __ATOMIC_RELAXED);
      }
      key = &derived;
    } else {
      uint32_t cnt = __atomic_fetch_add(&native_aes_unsupported_key, 1, __ATOMIC_RELAXED);
      if (cnt < 16 && native_aes_registered) {
        IOLog("NativeAES: unsupported key sel=0x%x bits=%u op=%u bytes=%llu\n", key->selector, key->bits, op, bytes);
      }
      return kIOReturnUnsupported;
    }
  }
  if (key->bits != 128 && key->bits != 192 && key->bits != 256) {
    cc_clear(sizeof(derived), &derived);
    return kIOReturnBadArgument;
  }
  if (inputOffset > input->getLength() || bytes > input->getLength() - inputOffset ||
      outputOffset > output->getLength() || bytes > output->getLength() - outputOffset) {
    cc_clear(sizeof(derived), &derived);
    return kIOReturnBadArgument;
  }
  const uint64_t entered = mach_absolute_time();
  unsigned char *buffer = static_cast<unsigned char *>(IOMalloc(4096));
  if (!buffer) {
    cc_clear(sizeof(derived), &derived);
    return kIOReturnNoMemory;
  }
  IOReturn result = input->prepare();
  if (result) {
    IOFree(buffer, 4096);
    cc_clear(sizeof(derived), &derived);
    return result;
  }
  result = output->prepare();
  if (result) {
    input->complete();
    IOFree(buffer, 4096);
    cc_clear(sizeof(derived), &derived);
    return result;
  }
  unsigned char chaining[16] = {};
  if (isCbc && iv) memcpy(chaining, iv->bytes, 16);
  for (unsigned long long done = 0; done < bytes; ) {
    size_t count = static_cast<size_t>(bytes - done > 4096 ? 4096 : bytes - done);
    if (input->readBytes(inputOffset + done, buffer, count) != count ||
        runAesBlocks(buffer, buffer, count, chaining, *key, op) ||
        output->writeBytes(outputOffset + done, buffer, count) != count) {
      result = kIOReturnIOError;
      break;
    }
    done += count;
  }
  if (!result) {
    if (isCbc && iv) memcpy(iv->bytes, chaining, 16);
    __atomic_fetch_add(&native_aes_completed, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_aes_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_fetch_add(&native_aes_ticks, mach_absolute_time() - entered, __ATOMIC_RELAXED);
  }
  cc_clear(4096, buffer);
  IOFree(buffer, 4096);
  cc_clear(sizeof(chaining), chaining);
  cc_clear(sizeof(derived), &derived);
  output->complete();
  input->complete();
  if (callback) {
    callback(refcon, result);
    return kIOReturnSuccess;
  }
  return result;
}

IOReturn NativeAES::performAES(void *input, void *output, task_t task, unsigned long long bytes,
                              IOAESIV *iv, IOAESOperation operation, IOAESKeyData *key,
                              IOAESCompletion callback, void *refcon)
{
  if (!task || !input || !output || !bytes) return kIOReturnBadArgument;
  IOMemoryDescriptor *source = IOMemoryDescriptor::withAddressRange(
      reinterpret_cast<mach_vm_address_t>(input), bytes, kIODirectionOut, task);
  IOMemoryDescriptor *destination = IOMemoryDescriptor::withAddressRange(
      reinterpret_cast<mach_vm_address_t>(output), bytes, kIODirectionIn, task);
  if (!source || !destination) {
    if (source) source->release();
    if (destination) destination->release();
    return kIOReturnNoMemory;
  }
  IOReturn result = performAES(source, destination, bytes, iv, operation, key, 0, 0, callback, refcon);
  source->release();
  destination->release();
  return result;
}
