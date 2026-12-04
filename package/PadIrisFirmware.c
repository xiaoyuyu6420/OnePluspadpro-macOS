// SPDX-License-Identifier: BSD-2-Clause-Patent
// The same signed IRIS33 image supplies the decoder and encoder on OPD2404.
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <IOKit/IOLib.h>
#include <libkern/crypto/sha2.h>
#include "QcomMdt.h"
#include "PadIrisBoard.h"

static int read_image(void *ctx, uint64_t offset, void *dest, size_t size)
{
    if (offset > PAD_IRIS_FILE_BYTES || size > PAD_IRIS_FILE_BYTES - offset) return EINVAL;
    memcpy(dest, (uint8_t *)ctx + offset, size);
    return 0;
}

int opd2404_iris_read_firmware(struct PadIrisFirmware *fw)
{
    static const uint8_t expected[] = PAD_IRIS_SHA256;
    vnode_t root = vfs_rootvnode();
    if (!root) return EAGAIN;
    vnode_put(root);
    vnode_t vnode = NULLVP;
    vfs_context_t ctx = vfs_context_kernel();
    int error = vnode_open(PAD_IRIS_PATH, FREAD, 0, 0, &vnode, ctx);
    if (error) return error;
    struct vnode_attr attr;
    VATTR_INIT(&attr);
    VATTR_WANTED(&attr, va_data_size);
    error = vnode_getattr(vnode, &attr, ctx);
    if (!error && (vnode_vtype(vnode) != VREG || !VATTR_IS_SUPPORTED(&attr, va_data_size) ||
                   attr.va_data_size != PAD_IRIS_FILE_BYTES)) error = EFTYPE;
    if (!error) {
        fw->file = IOMallocData(PAD_IRIS_FILE_BYTES);
        if (!fw->file) error = ENOMEM;
    }
    if (!error) {
        int resid = PAD_IRIS_FILE_BYTES;
        error = vn_rdwr(UIO_READ, vnode, (caddr_t)fw->file, PAD_IRIS_FILE_BYTES, 0, UIO_SYSSPACE,
                        IO_NOAUTH, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        if (!error && resid) error = EIO;
    }
    vnode_close(vnode, FREAD, ctx);
    if (error) return error;
    SHA256_CTX hash;
    uint8_t digest[32];
    SHA256_Init(&hash);
    SHA256_Update(&hash, fw->file, PAD_IRIS_FILE_BYTES);
    SHA256_Final(digest, &hash);
    if (memcmp(expected, digest, sizeof(digest))) return EFTYPE;
    if (qcom_mdt_parse(&fw->image, PAD_IRIS_FILE_BYTES, read_image, fw->file) || !fw->image.relocatable ||
        qcom_mdt_span(&fw->image) > PAD_IRIS_REGION_BYTES) return EINVAL;
    for (unsigned i = 0; i < fw->image.count; ++i) {
        if (!fw->image.segment[i].load) continue;
        const QcomMdtSegment *seg = &fw->image.segment[i];
        if (seg->file_size && (seg->file_offset > PAD_IRIS_FILE_BYTES ||
            seg->file_size > PAD_IRIS_FILE_BYTES - seg->file_offset)) return EFTYPE;
        if (qcom_mdt_place(&fw->image, i, PAD_IRIS_REGION_BASE, PAD_IRIS_REGION_BYTES, &fw->offsets[i])) return EINVAL;
        ++fw->loads;
    }
    fw->metadata_bytes = qcom_mdt_metadata_size(&fw->image);
    if (!fw->metadata_bytes || fw->metadata_bytes > PAD_IRIS_FILE_BYTES) return EFTYPE;
    fw->metadata = IOMallocData(fw->metadata_bytes);
    if (!fw->metadata) return ENOMEM;
    return qcom_mdt_metadata(&fw->image, read_image, fw->file, fw->metadata, fw->metadata_bytes) ? EINVAL : 0;
}

void opd2404_iris_release_firmware(struct PadIrisFirmware *fw)
{
    if (fw->metadata) IOFreeData(fw->metadata, fw->metadata_bytes);
    if (fw->file) IOFreeData(fw->file, PAD_IRIS_FILE_BYTES);
    bzero(fw, sizeof(*fw));
}
