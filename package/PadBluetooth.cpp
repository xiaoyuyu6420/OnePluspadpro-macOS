// SPDX-License-Identifier: BSD-2-Clause-Patent
// caihong WCN7850, QUP2 SE6, GPIO24..27, GIC SPI 461. Use the GENI FIFO so
// the other clients of the QUP2 IOMMU stream keep their original mappings.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSData.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <sys/ttycom.h>
#include <IOKit/IOLocks.h>
#include <libkern/crypto/sha2.h>
#include "qbt.h"
#include "qbt_transport.h"
#include "qbt_geni_regs.h"
#include "PadBluetoothHci.h"
#include "PadBluetoothHciShim.inc"
#include "PadQupSerialVote.h"
extern "C" int armcpu_spi_attach(uint32_t,bool,void(*)(void *),void *,uint32_t *,uint64_t *);
extern "C" int armcpu_spi_mask(uint32_t,bool);
extern "C" void opd2404_bt_tty_finish_close(void);
extern "C" uint32_t opd2404_bt_tty_drain_waiters;
extern "C" bool opd2404_bt_tty_wire_idle(void);

extern "C" bool opd2404_bluetooth_read_public_address(uint8_t out[6]) {
    auto *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    auto *node = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane);
    auto *boot = chosen ? OSDynamicCast(OSData, chosen->getProperty("mac-address-bluetooth0")) : nullptr;
    auto *local = node ? OSDynamicCast(OSData, node->getProperty("local-mac-address")) : nullptr;
    bool valid = local && local->getLength() == 6 && boot && local->isEqualTo(boot);
    if (valid) {
        memcpy(out, local->getBytesNoCopy(), 6);
        const uint8_t zero[6]{};
        valid = !(out[0] & 1) && memcmp(out, zero, 6) != 0;
    }
    OSSafeReleaseNULL(node);
    OSSafeReleaseNULL(chosen);
    return valid;
}

namespace {
using Registers = volatile uint32_t *;
Registers gcc, uart, pins;
qbt *controller;
unsigned started, pending, request, irqMasked, depth;
bool irqAttached, configured, pinOwner, powerOwner, receiver, ready;
bool flowEnabled, rxPaused;
IOLock *modemLock;
bool modemOnline, clientRts = true, clientDtr = true;
uint32_t addedVotes, oldPower[2], oldPins[4];
uint8_t address[6], partial[4];
unsigned pos, count;
IOService *radio;
struct Stats {
    uint32_t stage, fw, mode, status, dfs, baud, div, lines, tx, rx, irqs, product, soc, rom, patch, segments, acks, state;
    uint32_t discovery, replies, reports, rxPauses, rxResumes, txClockSleeps, txClockWakes;
    uint32_t fifoFaults, lastMasterFault, lastSecondaryFault;
    int error;
};
Stats trace;
PadHciStream nativeTxStream{}, nativeRxStream{};
PadHciCommands nativeCommands{}, closedCommands{};
PadBtVscShim vscShim{};
uint32_t closedGeneration;
#define SET(k,v) __atomic_store_n(&trace.k,(v),__ATOMIC_RELAXED)
#define GET(k) __atomic_load_n(&trace.k,__ATOMIC_RELAXED)
#define ADD(k,v) __atomic_add_fetch(&trace.k,(v),__ATOMIC_RELAXED)
constexpr unsigned irq = 493, rcg = 0x1e760;
constexpr uint32_t rxEvents=(1u<<26)|(1u<<27), txDone=1;
constexpr uint32_t txFaults = G_CMD_ERRORS | (3u << 28); // master command or TX FIFO access
constexpr uint32_t rxFaults = G_CMD_ERRORS | (3u << 24); // secondary command or RX FIFO access
Registers map(uint64_t pa, size_t length) {
    auto *d=IOMemoryDescriptor::withPhysicalAddress(pa,length,kIODirectionInOut);
    auto *m=d?d->map(kIOMapInhibitCache):nullptr;
    OSSafeReleaseNULL(d);
    // Dedicated board mappings live as long as the character device.
    return m ? reinterpret_cast<Registers>(m->getVirtualAddress()) : nullptr;
}
void write(Registers r,unsigned reg,uint32_t value) {
    r[reg/4]=value; __asm__ volatile("dsb sy" ::: "memory");
}
void setBits(Registers r,unsigned reg,uint32_t mask,uint32_t val) {
    write(r,reg,(r[reg/4]&~mask)|(val&mask));
}
uint64_t now(void *) { uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns; }
void wake(void *) {
    __atomic_store_n(&pending,1,__ATOMIC_RELEASE); thread_wakeup((event_t)&pending);
}
void waitUntil(void *,uint64_t end) {
    if (__atomic_exchange_n(&pending,0,__ATOMIC_ACQ_REL)) return;
    if (end==UINT64_MAX) assert_wait((event_t)&pending,THREAD_UNINT);
    else { uint64_t t; nanoseconds_to_absolutetime(end,&t);assert_wait_deadline((event_t)&pending,THREAD_UNINT,t); }
    if (__atomic_exchange_n(&pending,0,__ATOMIC_ACQ_REL)) clear_wait(current_thread(),THREAD_AWAKENED);
    else thread_block(THREAD_CONTINUE_NULL);
}
void interrupt(void *) {
    armcpu_spi_mask(irq,true);
    __atomic_store_n(&irqMasked,1,__ATOMIC_RELEASE); ADD(irqs,1);wake(nullptr);
}
bool idleTx(void *) { return !(uart[G_STATUS/4]&1) && !(uart[G_TX_FIFO_STATUS/4]&0xffffff); }
int setBaud(void *,uint32_t baud) {
    if (baud!=115200 && baud!=3000000) return -EINVAL;
    const unsigned source=baud==115200?14745600:48000000;
    const unsigned m=baud==115200?768:4,n=baud==115200?15625:25;
    const uint32_t dfs=gcc[(rcg+0x14)/4]; SET(dfs,dfs);
    unsigned div=0;
    if (dfs == UINT32_MAX) return -ENXIO;
    if (dfs&1) {
        for (unsigned l=0;l<8;++l) {
            const uint32_t cfg=gcc[(rcg+0x1c+4*l)/4];
            if (((cfg>>8)&7)!=6 || ((cfg>>12)&3)!=2) continue;
            const unsigned num=gcc[(rcg+0x5c+4*l)/4]&65535;
            const unsigned den=num+(~gcc[(rcg+0x9c+4*l)/4]&65535);
            const unsigned hid=(cfg&31)?(cfg&31)+1:2;
            const uint64_t a=600000000ull*num, b=uint64_t(baud)*16*den*hid;
            if (!a || !b || a%b || a/b>0xfff) continue;
            div=unsigned(a/b);write(uart,G_CLK_SEL,l);break;
        }
    } else {
        if (gcc[rcg/4]&1) return -EBUSY;
        setBits(gcc,rcg+8,65535,m);setBits(gcc,rcg+12,65535,~(n-m));setBits(gcc,rcg+16,65535,~n);
        setBits(gcc,rcg+4,0x371f,0x2601);setBits(gcc,rcg,1,1);
        for(unsigned i=0;i<100 && (gcc[rcg/4]&1);++i) IODelay(1);
        if (gcc[rcg/4]&1) return -ETIMEDOUT;
        div=source/(baud*16);
    }
    if (!div) return -ENOTSUP;
    write(uart,G_M_CLK,(div<<4)|1);write(uart,G_S_CLK,(div<<4)|1);
    SET(baud,baud);SET(div,div);return 0;
}
unsigned lines() {
    unsigned bits=0;const unsigned gpios[]={24,25,26,27,17,18};
    for(unsigned i=0;i<6;++i) bits|=(pins[(0x1000*gpios[i]+4)/4]&1)<<i;
    return bits;
}
size_t uartWrite(void *,const uint8_t *data,size_t length) {
    if (!length || !idleTx(nullptr)) return 0;
    const size_t n=length<depth*4?length:depth*4;
    // Leave new fault indications for the executor's pump before reusing TX.
    if (uart[G_M_IRQ/4] & txFaults) { wake(nullptr); return 0; }
    write(uart,G_M_CLEAR,txDone); write(uart,G_TX_LEN,n);
    write(uart,G_M_CMD,1u<<27);
    for(size_t i=0;i<n;i+=4) {
        uint32_t w=0;for(unsigned j=0;j<4 && i+j<n;j++) w|=uint32_t(data[i+j])<<(j*8);
        write(uart,0x700,w);
    }
    ADD(tx,n);return n;
}
// Only the GENI worker changes receiver and protocol flow. A tty client may
// independently hold RTS low. Both must allow reception before releasing RFR.
bool receiverReadyLocked() {
    return flowEnabled && !rxPaused && clientRts;
}
void writeRfrLocked() {
    write(uart, G_MANUAL_RFR, receiverReadyLocked() ? 0 : G_RFR_OFF);
}
void setRxPaused(bool paused) {
    if (rxPaused == paused) return;
    IOLockLock(modemLock);
    rxPaused = paused;
    if (paused) {
        writeRfrLocked();
        write(uart, G_S_IRQ_EN, rxFaults);
        ADD(rxPauses, 1);
    } else {
        write(uart, G_S_IRQ_EN, rxEvents | rxFaults);
        writeRfrLocked();
        ADD(rxResumes, 1);
    }
    IOLockUnlock(modemLock);
}
void pump(void *) {
    if (!receiver) return;
    uint32_t m=uart[G_M_IRQ/4],s=uart[G_S_IRQ/4];
    if(m) write(uart,G_M_CLEAR,m);
    if(s) write(uart,G_S_CLEAR,s);
    if ((m & txFaults) || (s & rxFaults)) {
        // H4 has no resynchronization marker. After an overrun a later
        // payload byte could look like a packet type or a length.
        SET(lastMasterFault, m & txFaults);
        SET(lastSecondaryFault, s & rxFaults);
        ADD(fifoFaults, 1);
        armcpu_spi_mask(irq, true);
        receiver = false;
        qbt_fail(controller, (s & (1u << 25)) ? -EOVERFLOW : -EIO);
        return;
    }
    for(unsigned words=0;;) {
        if(pos<count) {
            pos+=qbt_receive(controller,partial+pos,count-pos);
            if(pos<count) {
                // A serial read or close wakes this worker when there is
                // room again. TX completion interrupts stay enabled.
                setRxPaused(true);
                break;
            }
        }
        const uint32_t f=uart[0x804/4];
        if(!(f&0x1ffffff)) {
            setRxPaused(false);
            break;
        }
        if (words == 256) { wake(nullptr); break; }
        uint32_t w=uart[0x780/4];count=4;pos=0;
        ++words;
        const unsigned last=(f>>28)&7;
        if((f&0x1ffffff)==1 && (f>>31) && last && last<4) count=last;
        for(unsigned i=0;i<count;i++,w>>=8) partial[i]=uint8_t(w);
        ADD(rx,count);
    }
    if (__atomic_exchange_n(&irqMasked,0,__ATOMIC_ACQ_REL)) armcpu_spi_mask(irq,false);
}
int flow(void *,bool enabled) {
    IOLockLock(modemLock);
    flowEnabled = enabled;
    // GENI TX_CTS_MASK ignores the peer's CTS across the ROM baud switch.
    setBits(uart, G_TX_CFG, 2, enabled ? 0 : 2);
    writeRfrLocked();
    IOLockUnlock(modemLock);
    return 0;
}
int clockControl(void *, bool enabled) {
    // The FIFO transport keeps the secondary sequencer listening for in-band
    // wake. The idle master serial clock has its own enable in GENI 0x48.
    if (!receiver) return enabled ? 0 : -EBUSY;
    const uint32_t master = uart[G_M_CLK / 4];
    const uint32_t slave = uart[G_S_CLK / 4];
    if (master == UINT32_MAX || !(slave & 1) || slave == UINT32_MAX) return -EIO;
    if (bool(master & 1) == enabled) return 0;
    if (!enabled && (!idleTx(nullptr) || rxPaused || pos < count || qbt_transport_tx_pending()))
        return -EBUSY;
    const uint32_t value = (master & ~1u) | unsigned(enabled);
    write(uart, G_M_CLK, value);
    if (uart[G_M_CLK / 4] != value) {
        write(uart, G_M_CLK, master);
        return -EIO;
    }
    if (enabled) ADD(txClockWakes, 1);
    else ADD(txClockSleeps, 1);
    return 0;
}
void *alloc(void *,size_t n) {return IOMallocData(n);}
void release(void *,void *p,size_t n) {IOFreeData(p,n);}
size_t deliverRawRx(const uint8_t *p, size_t n, bool fromController) {
    size_t accepted = qbt_transport_receive(p, n);
    const uint32_t before = nativeCommands.adverts;
    const uint32_t beforeRej = nativeCommands.rejected;
    padHciCount(nativeRxStream, nativeCommands, p, accepted);
    if (nativeCommands.adverts != before) ADD(reports, nativeCommands.adverts - before);
    if (fromController && nativeCommands.rejected != beforeRej) {
        vscShim.stdErrors++;
        vscShim.lastStdError = (nativeCommands.lastRx << 8) | (nativeCommands.lastStatus & 0xffu);
        if (vscShim.stdErrors <= 16) {
            const auto *tx = vscShim.findRecentTx(nativeCommands.lastRx);
            if (tx) {
                IOLog("[caihong bt-shim] controller rejected opcode=0x%04x status=0x%02x plen=%u p=%02x %02x %02x %02x %02x %02x %02x\n",
                      nativeCommands.lastRx, nativeCommands.lastStatus, tx->plen,
                      tx->params[0], tx->params[1], tx->params[2], tx->params[3],
                      tx->params[4], tx->params[5], tx->params[6]);
            } else {
                IOLog("[caihong bt-shim] controller rejected opcode=0x%04x status=0x%02x\n",
                      nativeCommands.lastRx, nativeCommands.lastStatus);
            }
        }
    }
    return accepted;
}
size_t deliverControllerRx(const uint8_t *p, size_t n) {
    return deliverRawRx(p, n, true);
}
size_t nativeRx(void *,const uint8_t *p,size_t n) {
    return vscShim.forwardRealRx(p, n, deliverControllerRx);
}
size_t deliverShimRx(const uint8_t *p, size_t n) {
    return deliverRawRx(p, n, false);
}
void closeNativeStats() {
    __atomic_add_fetch(&closedGeneration, 1u, __ATOMIC_ACQ_REL);
    __atomic_store_n(&closedCommands.lastTx, nativeCommands.lastTx, __ATOMIC_RELAXED);
    __atomic_store_n(&closedCommands.lastRx, nativeCommands.lastRx, __ATOMIC_RELAXED);
    __atomic_store_n(&closedCommands.lastStatus, nativeCommands.lastStatus, __ATOMIC_RELAXED);
    __atomic_store_n(&closedCommands.firstError, nativeCommands.firstError, __ATOMIC_RELAXED);
    __atomic_store_n(&closedCommands.completed, nativeCommands.completed, __ATOMIC_RELAXED);
    __atomic_store_n(&closedCommands.sent, nativeCommands.sent, __ATOMIC_RELAXED);
    __atomic_add_fetch(&closedGeneration, 1u, __ATOMIC_RELEASE);
}
int getFirmware(void *, const char *name, const uint8_t **bytes, size_t *size) {
    static const struct { const char *name, *property; size_t length; uint8_t digest[32]; } stock[] = {
#include "PadBluetoothFirmware.inc"
    };
    OSSharedPtr<IORegistryEntry> chosen(IORegistryEntry::fromPath("/chosen", gIODTPlane), OSNoRetain);
    *bytes = nullptr;
    *size = 0;
    for (const auto &f : stock) {
        if (strcmp(name, f.name)) continue;
        auto *data = chosen ? OSDynamicCast(OSData, chosen->getProperty(f.property)) : nullptr;
        if (!data || data->getLength() != f.length) return -ENOENT;
        auto *blob = static_cast<const uint8_t *>(data->getBytesNoCopy());
        uint8_t digest[SHA256_DIGEST_LENGTH];
        SHA256_CTX hash;
        SHA256_Init(&hash);
        SHA256_Update(&hash, blob, f.length);
        SHA256_Final(digest, &hash);
        if (memcmp(digest, f.digest, sizeof(digest))) return -EIO;
        *bytes = blob;
        *size = f.length;
        return 0;
    }
    return -ENOENT;
}
void dropFirmware(void *,const uint8_t *,size_t) {}
void logBt(void *,int level,const char *line) {if(level<=3) printf("[caihong bluetooth] %s\n",line);}
void hci(void *,bool tx,uint8_t type,const uint8_t *data,size_t n) {
    // Only count standard controller replies and advertising reports.
    if(tx && type==1 && n>=3) ADD(discovery,1);
    if(!tx && type==4 && n>=2) {
        if(data[0]==0x0e || data[0]==0x0f) ADD(replies,1);
    }
}
int prepare() {
    if (!gcc) gcc=map(0x100000,0x80000);
    if (!uart) uart=map(0x898000,0x4000);
    if (!pins) pins=map(0xf100000,0x20000);
    if(!gcc || !pins || !uart) return -ENOMEM;
    SET(stage,2);
    constexpr uint32_t mask=0x40f;
    const uint32_t old = padUpdateQupSerialVotes(gcc + 0x52010/4, mask, mask);
    if (old == UINT32_MAX) return -ENODEV;
    addedVotes = mask & ~old;
    bool clocks=false;
    for(unsigned i=0;i<50 && !clocks;++i) {
        clocks=true;const unsigned cb[]={0x232a4,0x23294,0x2328c,0x23290,0x1e754};
        for(unsigned j=0;j<5;++j) {auto v=gcc[cb[j]/4]; if(v==UINT32_MAX || ((v>>31)&&!((j==2||j==3)&&(v&2)))) clocks=false;}
        if(!clocks) IODelay(10);
    }
    if(!clocks) return -ETIMEDOUT;
    SET(stage,3); SET(fw,uart[G_FW_REV/4]);SET(mode,uart[0x64/4]);SET(status,uart[G_STATUS/4]);
    if(((GET(fw)>>8)&255)!=2 || (GET(mode)&1) || (GET(status)&0x1001)) return -ENOTSUP;
    depth=(uart[0xe24/4]>>16)&0xff;
    unsigned rxDepth=(uart[0xe28/4]>>16)&0xff;
    if(depth<4 || rxDepth<4) return -ENXIO;
    int e=setBaud(nullptr,115200);if(e) return e;
    SET(stage,4);
    for(unsigned i=0;i<4;++i) {
        oldPins[i]=pins[(24+i)*1024];
        if(((oldPins[i]>>2)&15)>1) return -EBUSY;
    }
    oldPower[0]=pins[17*1024];oldPower[1]=pins[17*1024+1]&2;
    if((oldPower[0]&0x3c) || ((oldPower[0]&0x200) && oldPower[1])) return -EBUSY;
    write(pins,17*4096+4,0);write(pins,17*4096,0x3c0);powerOwner=true;
    IOSleep(100);
    write(uart,G_IRQ_EN,0);write(uart,0xe18,0);write(uart,G_DMA_MODE,0);configured=true;
    setBits(uart,G_CGC,0x7f,0x7f);write(uart,G_OUTPUT,0x7f);write(uart,G_FORCE_DEFAULT,1);
    write(uart,0x240,0x431c);write(uart,G_LOOPBACK,0);write(uart,G_TX_CFG,0);write(uart,G_RX_CFG,0);
    write(uart,G_TX_WORD,8);write(uart,G_RX_WORD,8);write(uart,G_TX_STOP,0);
    write(uart,G_TX_PARITY,0);write(uart,G_RX_PARITY,0);write(uart,G_RX_STALE,160);
    write(uart,G_TX_PACK0,(0xe|(0x10eu<<10)));write(uart,G_TX_PACK1,(0x20e|(0x30fu<<10)));
    write(uart,G_RX_PACK0,(0xe|(0x10eu<<10)));write(uart,G_RX_PACK1,(0x20e|(0x30fu<<10)));write(uart,G_BYTE_GRAN,0);
    write(uart,G_RX_WM,1);write(uart,G_RX_RFR_WM,rxDepth-2);
    write(pins,17*4096+4,2);IOSleep(60);
    const unsigned active[]={4,5,7,4}; // stock 2mA, CTS/RTS/TX/RX mux and pulls.
    for(unsigned i=0;i<4;++i) write(pins,(24+i)*4096,active[i]);
    pinOwner=true;
    IOLockLock(modemLock);
    flowEnabled = true;
    rxPaused = false;
    clientRts = clientDtr = true;
    writeRfrLocked();
    IOLockUnlock(modemLock);
    if(!irqAttached) {if(armcpu_spi_attach(irq,false,interrupt,nullptr,nullptr,nullptr)) return -EIO;irqAttached=true;}
    write(uart,G_M_CLEAR,UINT32_MAX);write(uart,G_S_CLEAR,UINT32_MAX);
    write(uart,G_M_IRQ_EN,(1u<<31)|txDone|txFaults);write(uart,G_S_IRQ_EN,rxEvents|rxFaults);
    write(uart,G_S_CMD,(1u<<27)|(1u<<7)); receiver=true;count=pos=0;
    write(uart,G_IRQ_EN,12);armcpu_spi_mask(irq,false);SET(lines,lines());SET(stage,5);
    return 0;
}
int stop() {
    IOLockLock(modemLock);
    modemOnline = false;
    IOLockUnlock(modemLock);
    if (configured) {
        if(irqAttached) armcpu_spi_mask(irq,true);
        write(uart,G_IRQ_EN,0);write(uart,G_M_IRQ_EN,0);write(uart,G_S_IRQ_EN,0);
        if(uart[G_STATUS/4]&0x1000) write(uart,G_S_CTRL,4);
        if(uart[G_STATUS/4]&1) write(uart,G_M_CTRL,4);
        for(unsigned i=0;i<1000 && (uart[G_STATUS/4]&0x1001);++i) IODelay(1);
        if(uart[G_STATUS/4]&0x1000) write(uart,G_S_CTRL,2);
        if(uart[G_STATUS/4]&1) write(uart,G_M_CTRL,2);
        for(unsigned i=0;i<1000 && (uart[G_STATUS/4]&0x1001);++i) IODelay(1);
        receiver = false;
        if (uart[G_STATUS/4] & 0x1001) return -ETIMEDOUT;
        // The next ROM session starts with a fresh H4 frame.
        for (unsigned i=0; i<256 && (uart[0x804/4]&0x1ffffff); ++i) (void)uart[0x780/4];
        pos=count=0;
        configured=false;
    }
    if(powerOwner) {write(pins,17*4096+4,0);write(pins,17*4096,oldPower[0]);write(pins,17*4096+4,oldPower[1]);powerOwner=false;}
    if(pinOwner) {for(unsigned i=0;i<4;++i)write(pins,(24+i)*4096,oldPins[i]);pinOwner=false;}
    // The four wrapper branches are shared. Drop only our dedicated SE6 vote.
    if (gcc && (addedVotes & (1u << 10)) &&
        padUpdateQupSerialVotes(gcc + 0x52010/4, 1u << 10, 0) == UINT32_MAX)
        return -EIO;
    addedVotes = 0;
    return 0;
}
void publish() {
    if(radio) return;
    IOService *r=new IOService;
    if(!r) return;
    if(!r->init()){r->release();return;}
    r->setName("bluetooth");
    r->setProperty("compatible","qcom,wcn7850-bt");r->setProperty("device_type","bluetooth");
    // Read the transport selected for this OS from the boot-time radio node.
    // macOS 26C5035r uses value 3 for its serial HCI transport.
    auto *node = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane);
    auto *encoding = node ? OSDynamicCast(OSData, node->getProperty("transport-encoding")) : nullptr;
    uint32_t serialEncoding = 3;
    if (encoding && encoding->getLength() == sizeof(serialEncoding))
        r->setProperty("transport-encoding", encoding);
    else
        r->setProperty("transport-encoding", &serialEncoding, sizeof(serialEncoding));
    uint32_t speed = GET(baud);
    r->setProperty("transport-speed",&speed,sizeof(speed));
    r->setProperty("local-mac-address",address,6);
    if (node) { node->setProperty("local-mac-address", address, 6); node->release(); }
    if(!r->attach(IOService::getPlatform())){r->release();return;}
    auto *chosen=IORegistryEntry::fromPath("/chosen",gIODTPlane);
    if(chosen) {chosen->setProperty("mac-address-bluetooth0",address,6);chosen->release();}
    radio=r;r->registerService();
}
int powerRequest(void *,bool on) {__atomic_store_n(&request,on?1u:2u,__ATOMIC_RELEASE);wake(nullptr);return 0;}
void worker(void *,wait_result_t) {
    thread_set_thread_name(current_thread(),"caihong-bluetooth");
    qbt_platform ops{nullptr,alloc,release,now,uartWrite,idleTx,setBaud,flow,clockControl,pump,waitUntil,nativeRx,getFirmware,dropFirmware,logBt,hci};
    controller=qbt_create(&ops);
    qbt_transport_ops transport{nullptr,wake,powerRequest};
    modemLock = IOLockAlloc();
    int e=controller && modemLock && opd2404_bluetooth_read_public_address(address)?qbt_transport_init(&transport):ENXIO;
    SET(stage,1);
    if(e){SET(error,e);thread_terminate(current_thread());return;}
    bool active=false;
    size_t emptyTxCapacity = 0;
    __atomic_store_n(&request,1,__ATOMIC_RELEASE);
    for(;;) {
        unsigned action=__atomic_exchange_n(&request,0,__ATOMIC_ACQ_REL);
        if(action==1) {
            if(!ready) {
                // A timed-out FIFO abort retains its pin and clock ownership.
                // Finish that abort before taking a new hardware snapshot.
                e=(configured || addedVotes) ? stop() : 0;
                if(!e) e=prepare();
                if(!e) {e=qbt_boot(controller,3000000,address);}
                qbt_info info{};qbt_get_info(controller,&info);SET(state,info.state);SET(product,info.product);
                SET(soc,info.soc);SET(rom,info.rom);SET(patch,info.patch);SET(error,e);
                if(receiver) SET(lines,lines());
                qbt_stats st{};qbt_get_stats(controller,&st);SET(segments,st.tlv_sent);SET(acks,st.tlv_acks);
                if(e) stop();else {
                    IOLockLock(modemLock);
                    modemOnline = true;
                    IOLockUnlock(modemLock);
                    ready=true;publish();SET(stage,6);
                }
            }
            qbt_info current{};
            qbt_get_info(controller, &current);
            qbt_transport_power_result(true,e<0?-e:e,current.firmware,GET(baud));
        } else if(action==2) {
            int shutdown = ready ? qbt_shutdown(controller) : 0;
            int stopped = stop();
            e = stopped ? stopped : shutdown;
            ready=false;active=false;SET(state,0);SET(error,e);SET(stage,1);
            qbt_transport_power_result(false,e < 0 ? -e : e,nullptr,0);
        }
        uint64_t deadline=UINT64_MAX;
        if(ready) {
            bool attached=qbt_transport_active();
            if (attached != active) {
                if (attached) {
                    nativeTxStream = {}; nativeRxStream = {}; nativeCommands = {};
                    vscShim.reset();
                } else {
                    vscShim.reset();
                    closeNativeStats();
                }
                qbt_set_service(controller, attached);
                // Both boot and detach empty the core's host queue. Record its
                // capacity here before taking the first byte from this client.
                if (attached) emptyTxCapacity = qbt_transmit_capacity(controller);
                active = attached;
            }
            pump(nullptr);
            vscShim.drainRx(deliverShimRx);
            if (active) {
                for (unsigned frames = 0; frames < 8; ++frames) {
                    const int action = vscShim.pullFrame(qbt_transport_tx_take);
                    if (action == 2) {
                        vscShim.drainRx(deliverShimRx);
                        continue;
                    }
                    if (action == 1) {
                        if (qbt_transmit_capacity(controller) < vscShim.txHave) break;
                        int error = qbt_transmit(controller, vscShim.txBuf, vscShim.txHave);
                        if (error) { qbt_fail(controller, error); break; }
                        padHciCount(nativeTxStream, nativeCommands, vscShim.txBuf, vscShim.txHave);
                        vscShim.consumeForwarded();
                        continue;
                    }
                    break;
                }
            }
            qbt_step(controller);
            qbt_info info{};
            qbt_get_info(controller,&info);
            if (info.state == 3) {
                // A partial frame on close or an IBS timeout ends this H4
                // session. Wake the current client and let the next open boot
                // the controller again from its ROM baud rate.
                e = info.error < 0 ? info.error : -EIO;
                SET(state,info.state);SET(error,e);SET(stage,1);
                qbt_shutdown(controller);
                stop();
                ready=false;active=false;
                qbt_transport_power_result(false,-e,nullptr,0);
            } else {
                deadline=qbt_deadline(controller);
                if (active && __atomic_load_n(&opd2404_bt_tty_drain_waiters, __ATOMIC_ACQUIRE)) {
                    if (!vscShim.txReady && !vscShim.txHave && qbt_transmit_capacity(controller) == emptyTxCapacity && idleTx(nullptr)) {
                        // Only this worker can take bytes out of either queue.
                        if (!opd2404_bt_tty_wire_idle()) deadline = 0;
                    } else if (deadline == UINT64_MAX) {
                        // The last FIFO interrupt can precede the master's idle indication.
                        deadline = now(nullptr) + 1000000;
                    }
                }
            }
        }
        if (!active) opd2404_bt_tty_finish_close();
        if (deadline) waitUntil(nullptr,deadline);
    }
}
}
// The OnePlus non-console UART reads active-low CTS from GENI_IOS.IO2_DATA_IN.
// DTR is a software flag, and DSR and carrier follow the stock four-wire UART.
extern "C" int opd2404_bt_modem_get(int *bits) {
    IOLockLock(modemLock);
    int error = ENXIO;
    if (modemOnline) {
        const uint32_t ios = uart[0x908 / 4];
        if (ios != UINT32_MAX) {
            // MANUAL_RFR programs the output. As in the stock serial driver,
            // report the effective output setting, and read the peer input live.
            *bits = TIOCM_DSR | TIOCM_CAR | (clientDtr ? TIOCM_DTR : 0) |
                    ((ios & 2) ? 0 : TIOCM_CTS) | (receiverReadyLocked() ? TIOCM_RTS : 0);
            error = 0;
        } else error = EIO;
    }
    IOLockUnlock(modemLock);
    return error;
}
extern "C" int opd2404_bt_modem_set(int mask, int bits) {
    IOLockLock(modemLock);
    const int error = modemOnline ? 0 : ENXIO;
    if (modemOnline) {
        if (mask & TIOCM_DTR) clientDtr = bits & TIOCM_DTR;
        if (mask & TIOCM_RTS) {
            clientRts = bits & TIOCM_RTS;
            writeRfrLocked();
        }
    }
    IOLockUnlock(modemLock);
    return error;
}
extern "C" void opd2404_bluetooth_start() {
    if(__atomic_exchange_n(&started,1,__ATOMIC_ACQ_REL)) return;
    thread_t t=THREAD_NULL;
    if(kernel_thread_start(worker,nullptr,&t)==KERN_SUCCESS)thread_deallocate(t);
}
extern "C" unsigned opd2404_bluetooth_report(char *out,size_t room) {
    if(!GET(stage)) return 0;
    int n=snprintf(out,room,"OPD2404 bluetooth: stage=%u error=%d fw=%x mode=%x status=%x dfs=%x baud=%u div=%u lines=%x tx=%u rx=%u irq=%u state=%u product=%x soc=%x rom=%x patch=%x segments=%u acks=%u cmd=%u replies=%u adverts=%u opens=%u rx_pauses=%u rx_resumes=%u tx_sleeps=%u tx_wakes=%u\n",
        GET(stage),GET(error),GET(fw),GET(mode),GET(status),GET(dfs),GET(baud),GET(div),GET(lines),GET(tx),GET(rx),GET(irqs),GET(state),GET(product),GET(soc),GET(rom),GET(patch),GET(segments),GET(acks),GET(discovery),GET(replies),GET(reports),qbt_transport_activity[2],GET(rxPauses),GET(rxResumes),GET(txClockSleeps),GET(txClockWakes));
    if (n <= 0 || size_t(n) >= room) return 0;
    if (GET(fifoFaults)) {
        int extra = snprintf(out+n, room-n, "OPD2404 hci-fifo: faults=%u master=%x secondary=%x\n",
                             GET(fifoFaults), GET(lastMasterFault), GET(lastSecondaryFault));
        if (extra > 0 && size_t(extra) < room-n) n += extra;
    }
    unsigned generation = __atomic_load_n(&closedGeneration, __ATOMIC_ACQUIRE);
    unsigned sent = __atomic_load_n(&closedCommands.sent, __ATOMIC_RELAXED);
    if (sent && !(generation & 1)) {
        int extra = snprintf(out+n,room-n,"OPD2404 hci-close: sent=%u responses=%u last_tx=%u last_rx=%u status=%u first_error=%u\n",
            sent, __atomic_load_n(&closedCommands.completed,__ATOMIC_RELAXED),
            __atomic_load_n(&closedCommands.lastTx,__ATOMIC_RELAXED), __atomic_load_n(&closedCommands.lastRx,__ATOMIC_RELAXED),
            __atomic_load_n(&closedCommands.lastStatus,__ATOMIC_RELAXED), __atomic_load_n(&closedCommands.firstError,__ATOMIC_RELAXED));
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (generation == __atomic_load_n(&closedGeneration,__ATOMIC_RELAXED) && extra>0 && size_t(extra)<room-n) n+=extra;
    }
    if (vscShim.vscCount || vscShim.stdErrors) {
        int extra = snprintf(out+n, room-n, "OPD2404 bt-shim: vsc=%u unique=%u std_err=%u last_err=%x scan_en=%x le_san=%u has_rand=%u\n",
                             vscShim.vscCount, vscShim.vscUnique, vscShim.stdErrors, vscShim.lastStdError,
                             unsigned(vscShim.lastScanEnable), vscShim.leSanitizedCount, unsigned(vscShim.hasRandomAddress));
        if (extra > 0 && size_t(extra) < room-n) n += extra;
    }
    return n;
}
