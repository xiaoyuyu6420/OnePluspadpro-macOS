// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD2404 whole-disk publication. Apple discovers partitions and mounts its own filesystems.
extern "C" {
#include <pexpert/device_tree.h>
}

static bool padIscProperty(const char *node, const char *key, void *out, unsigned bytes)
{
    DTEntry entry;
    const void *data;
    unsigned length = 0;
    if (SecureDTLookupEntry(nullptr, node, &entry) != kSuccess ||
        SecureDTGetProperty(entry, key, &data, &length) != kSuccess || length != bytes)
        return false;
    memcpy(out, data, bytes);
    return true;
}

static bool padIscHash(uint64_t first, uint64_t blocks, const uint8_t *expected, uint8_t *buffer)
{
    SHA256_CTX hash;
    uint8_t actual[32];
    SHA256_Init(&hash);
    while (blocks) {
        const unsigned count = static_cast<unsigned>(blocks < kDataMax / 4096 ? blocks : kDataMax / 4096);
        if (hostRead4k(0, first, count, buffer) != kIOReturnSuccess) return false;
        SHA256_Update(&hash, buffer, count * 4096);
        first += count;
        blocks -= count;
    }
    SHA256_Final(actual, &hash);
    return !memcmp(actual, expected, sizeof(actual));
}

struct PadIscManifest {
    uint64_t bytes, apfsOffset, apfsBytes;
    uint32_t sector;
    uint8_t uuid[16], prefix[32], suffix[32];
};

static bool padIscReadManifest(PadIscManifest &disk, uint8_t *buffer)
{
    const uint8_t zero[32] = {};
    uint8_t expected[32];
    char serial[sizeof("OPD!!!!!!!!")];
    if (!padIscProperty("/", "serial-number", serial, sizeof(serial)) ||
        memcmp(serial, "OPD!!!!!!!!", sizeof(serial)) ||
        !padIscProperty("/defaults", "opd2404-isc-manifest-sha256", expected, sizeof(expected)) ||
        !memcmp(expected, zero, 32)) return false;
    if (!gStoreGeometry.valid || gStoreGeometry.first != kIscRootFirst || gStoreGeometry.last != kIscRootLast ||
        gStoreGeometry.imageBytes != kIscImageBlocks * 4096 || gPadBootFirst != kPadBootFirst ||
        gPadBootLast != kPadBootLast || gPadDataFirst != kPadDataFirst || gPadDataLast != kPadDataLast ||
        !padIscHash(0, kIscPrimaryBlocks, kIscPrimaryDigest, buffer) ||
        !padIscHash(kIscLunBlocks - kIscBackupBlocks, kIscBackupBlocks, kIscBackupDigest, buffer) ||
        !padIscHash(kIscRootFirst, 1, kIscRootDigest, buffer) ||
        !padIscHash(kIscRootLast, 1, expected, buffer)) return false;

    // The final hash operation leaves the very same validated sector in buffer.
    if (memcmp(buffer, "OPDISC01", 8) || le32(buffer + 8) != 1 || le64(buffer + 16) != kIscDiskFirst ||
        memcmp(buffer + 48, "!!!!!!!!", 8) || !memcmp(buffer + 56, zero, 16) ||
        !memcmp(buffer + 72, zero, 32) || !memcmp(buffer + 168, zero, 32) ||
        !memcmp(buffer + 200, zero, 32)) return false;
    for (unsigned i = 232; i < 4096; ++i) if (buffer[i]) return false;
    disk.sector = le32(buffer + 12);
    disk.bytes = le64(buffer + 24);
    disk.apfsOffset = le64(buffer + 32);
    disk.apfsBytes = le64(buffer + 40);
    memcpy(disk.uuid, buffer + 56, 16);
    memcpy(disk.prefix, buffer + 104, 32);
    memcpy(disk.suffix, buffer + 136, 32);
    constexpr uint64_t maxHeader = 4 * 1024 * 1024;
    if ((disk.sector != 512 && disk.sector != 4096) || !disk.apfsOffset || !disk.apfsBytes ||
        ((disk.bytes | disk.apfsOffset | disk.apfsBytes) & 4095) ||
        disk.bytes > (kIscRootLast - kIscDiskFirst) * 4096 || disk.apfsOffset > maxHeader ||
        disk.apfsOffset >= disk.bytes || disk.apfsBytes >= disk.bytes - disk.apfsOffset) return false;
    const uint64_t tail = disk.bytes - disk.apfsOffset - disk.apfsBytes;
    return tail <= maxHeader && padIscHash(kIscDiskFirst, disk.apfsOffset / 4096, disk.prefix, buffer) &&
        padIscHash(kIscDiskFirst + (disk.bytes - tail) / 4096, tail / 4096, disk.suffix, buffer);
}

static bool padIscPartitions(const PadIscManifest &disk, uint8_t *buffer)
{
    // GPT encodes the first three fields of a partition type GUID little-endian.
    const uint8_t type[16] = {0x61,0x69,0x64,0x69,0,0x67,0xaa,0x11,0xaa,0x11,0,0x30,0x65,0x43,0xec,0xac};
    const uint8_t empty[16] = {};
    const uint64_t sectors = disk.bytes / disk.sector;
    if (hostRead4k(0, kIscDiskFirst + disk.sector / 4096, 1, buffer) != kIOReturnSuccess) return false;
    const uint8_t *header = buffer + disk.sector % 4096;
    if (memcmp(header, "EFI PART", 8) || le64(header + 24) != 1 || le64(header + 32) != sectors - 1 ||
        le32(header + 84) != 128) return false;
    const unsigned entries = le32(header + 80);
    const uint64_t table = le64(header + 72);
    if (!entries || entries > 128 || table < 2 || table >= disk.apfsOffset / disk.sector ||
        uint64_t(entries) * 128 > disk.apfsOffset - table * disk.sector) return false;
    unsigned used = 0;
    uint64_t loaded = UINT64_MAX;
    for (unsigned i = 0; i < entries; ++i) {
        const uint64_t pos = table * disk.sector + i * 128;
        if (loaded != pos / 4096) {
            loaded = pos / 4096;
            if (hostRead4k(0, kIscDiskFirst + loaded, 1, buffer) != kIOReturnSuccess) return false;
        }
        const uint8_t *entry = buffer + pos % 4096;
        if (!memcmp(entry, empty, 16)) continue;
        if (++used != 1 || memcmp(entry, type, 16) || !memcmp(entry + 16, empty, 16) ||
            le64(entry + 32) != disk.apfsOffset / disk.sector ||
            le64(entry + 40) != (disk.apfsOffset + disk.apfsBytes) / disk.sector - 1) return false;
    }
    if (used != 1 || hostRead4k(0, kIscDiskFirst + disk.bytes / 4096 - 1, 1, buffer) != kIOReturnSuccess) return false;
    header = buffer + 4096 - disk.sector;
    if (memcmp(header, "EFI PART", 8) || le64(header + 24) != sectors - 1 || le64(header + 32) != 1) return false;
    return hostRead4k(0, kIscDiskFirst + disk.apfsOffset / 4096, 1, buffer) == kIOReturnSuccess &&
        !memcmp(buffer + 32, "NXSB", 4) && le32(buffer + 36) == 4096 &&
        le64(buffer + 40) == disk.apfsBytes / 4096 && !memcmp(buffer + 72, disk.uuid, 16);
}

IOReturn NativeUfsBlock::iscIo(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                               IOStorageCompletion *completion)
{
    const uint32_t logical = gIscLogicalBlock;
    if (!online || !__atomic_load_n(&gIscPublished, __ATOMIC_ACQUIRE)) return kIOReturnNotReady;
    if (!buffer || !completion || !completion->action || !count || block >= bytes / logical ||
        count > bytes / logical - block || buffer->getLength() < count * logical) return kIOReturnBadArgument;
    const IODirection direction = buffer->getDirection();
    if (direction != kIODirectionIn && direction != kIODirectionOut) return kIOReturnBadArgument;
    const bool write = direction == kIODirectionOut;
    const uint64_t firstByte = absolute + block * logical, length = count * logical;
    const uint64_t end = firstByte + length;
    if (write && !padIscWritable(firstByte / 4096, (end + 4095) / 4096 - firstByte / 4096))
        return kIOReturnNotWritable;
    uint8_t *bounce = takeBounce();
    IOLockLock(windowLock);  // serialize overlapping 512-byte read-modify-writes on this one disk
    uint64_t done = 0;
    IOReturn status = kIOReturnSuccess;
    while (done < length) {
        const uint64_t at = firstByte + done;
        const size_t skip = at % 4096;
        const size_t chunk = static_cast<size_t>(length - done < kDataMax - skip ? length - done : kDataMax - skip);
        const unsigned blocks = static_cast<unsigned>((skip + chunk + 4095) / 4096);
        if (!write || skip || chunk != blocks * 4096U) {
            status = hostRead4k(0, at / 4096, blocks, bounce);
            if (status != kIOReturnSuccess) break;
        }
        if (write) {
            if (buffer->readBytes(done, bounce + skip, chunk) != chunk) { status = kIOReturnIOError; break; }
            status = hostWrite4k(0, at / 4096, blocks, bounce, true);
            if (status != kIOReturnSuccess) break;
        } else if (buffer->writeBytes(done, bounce + skip, chunk) != chunk) {
            status = kIOReturnIOError; break;
        }
        done += chunk;
    }
    IOLockUnlock(windowLock);
    giveBounce(bounce);
    completion->action(completion->target, completion->parameter, status, done);
    return kIOReturnSuccess;
}

extern "C" void opd2404_start_isc_disk(IOService *provider)
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("opd2404-isc", &enabled, sizeof(enabled)) || enabled != 1) return;
    if (!provider || !gStoreOpen || gStoreFirst != kPadDataFirst ||
        __atomic_load_n(&gIscPublished, __ATOMIC_ACQUIRE)) return;
    uint8_t *buffer = static_cast<uint8_t *>(IOMalloc(kDataMax));
    if (!buffer) return;
    PadIscManifest disk = {};
    const bool valid = padIscReadManifest(disk, buffer) && padIscPartitions(disk, buffer);
    IOFree(buffer, kDataMax);
    if (!valid) { IOLog("OPD2404: auxiliary disk identity or geometry rejected\n"); return; }
    auto *device = OSTypeAlloc(NativeUfsBlock);
    if (!device) return;
    if (device->init(static_cast<OSDictionary *>(nullptr)) &&
        device->configureIsc(kIscDiskFirst * 4096, disk.bytes) && device->attach(provider)) {
        gIscWriteFirst = kIscDiskFirst + disk.apfsOffset / 4096;
        gIscWriteBlocks = disk.apfsBytes / 4096;
        gIscLogicalBlock = disk.sector;
        __atomic_store_n(&gIscPublished, true, __ATOMIC_RELEASE);
        if (!device->start(provider)) {
            __atomic_store_n(&gIscPublished, false, __ATOMIC_RELEASE);
            device->detach(provider);
        } else {
            IOLog("OPD2404: published auxiliary UFS GPT disk (%llu bytes)\n", disk.bytes);
        }
    }
    device->release();
}
