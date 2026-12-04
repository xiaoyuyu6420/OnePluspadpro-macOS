// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bounded offline original lifecycle instrument; no desktop claim.
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSData.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <machine/machine_routines.h>
extern "C" void clean_dcache64(addr64_t, unsigned, int);
extern "C" void flush_dcache64(addr64_t, unsigned, int);
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" void native_gop_presenter_static_init(void) __asm__("__GLOBAL__sub_I_NativeGOPPresenter.cpp");
extern "C" IOService *native_gop_presenter_create(void);
static IOService *pendingLegacyDisplay;
static IOService *activeGOPPresenter,*activeGOPNub;
// GPU hand-off presenter (fb-gpu=1, phase 4): lives beside the display driver, which offers it frames instead of copying them.
static IOService *gpuHandoffPresenter;
extern "C" bool native_gop_gpu_offer(IOService *,void *display,IOMemoryDescriptor *,uint64_t stride,uint32_t width,uint32_t height,uint32_t format);
extern "C" void native_gop_presenter_set_source(IOService *presenter,IOService *nub);
volatile uint32_t native_legacy_gpu_fallbacks,native_legacy_gpu_last_status;
static IOService *activeLegacyDisplay;
// Keep one diagnostic mapping alive until reboot, even after backend stop.
// The pulse is permanently closed before any system-frame copy.
static IOMemoryMap *diagnosticAnchorMapping;
extern "C" int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) __attribute__((weak_import));
static IORegistryEntry *unitScaleChosen;
static bool unitScaleAdded,unitRotationAdded;
static void finishUnitScalePolicy(bool keep) {
    if(unitScaleChosen && !keep) {
        if(unitScaleAdded)unitScaleChosen->removeProperty("display-scale");
        if(unitRotationAdded)unitScaleChosen->removeProperty("display-rotation");
    }
    OSSafeReleaseNULL(unitScaleChosen);unitScaleAdded=false;unitRotationAdded=false;
}
static bool publishOrMatchWord(IORegistryEntry *entry,const char *key,uint32_t value,bool &added) {
    OSObject *previous=entry->getProperty(key);
    if(previous) {
        OSData *data=OSDynamicCast(OSData,previous);uint32_t word=0;
        if(!data || data->getLength()!=sizeof(word))return false;
        memcpy(&word,data->getBytesNoCopy(),sizeof(word));return word==value;
    }
    OSData *data=OSData::withBytes(&value,sizeof(value));
    bool result=data && entry->setProperty(key,data);OSSafeReleaseNULL(data);added=result;return result;
}
extern "C" {
volatile uint32_t native_legacy_stage;
volatile int native_legacy_meta_status=-1;
volatile uint32_t native_legacy_init_result,native_legacy_start_result,native_legacy_probe_match;
volatile uint32_t native_legacy_released;
volatile uint64_t native_legacy_object,native_legacy_nub,native_legacy_workloop;
volatile uint32_t native_legacy_guard_slot;
volatile uint64_t native_legacy_guard_object,native_legacy_guard_caller;
volatile int native_legacy_surface_status=-1;
volatile uint32_t native_legacy_surface_found;
volatile uint64_t native_legacy_video_base,native_legacy_video_bytes;
volatile uint64_t native_legacy_gop_map,native_legacy_gop_virtual,native_legacy_gop_physical,native_legacy_gop_bytes;
volatile uint32_t native_legacy_gop_width,native_legacy_gop_height;
volatile uint32_t native_legacy_registration_calls,native_legacy_properties_length;
volatile uint32_t native_legacy_dt_attached;
volatile int native_legacy_unit_scale_status=-1;
volatile uint32_t native_legacy_unit_scale_calls,native_legacy_chosen_scale,native_legacy_chosen_rotation;
volatile uint32_t native_legacy_pm_stage,native_legacy_pm_calls,native_legacy_pm_callbacks,native_legacy_pm_ordinal;
volatile int native_legacy_pm_status=-1;
volatile uint32_t native_legacy_swap_validation_calls,native_legacy_swap_validation_result,native_legacy_swap_validation_reason;
volatile uint64_t native_legacy_swap_request,native_legacy_swap_surface;
volatile uint32_t native_legacy_transfer_calls;
volatile int native_legacy_transfer_status=-1;
volatile uint64_t native_legacy_transfer_bytes,native_legacy_transfer_request;
volatile uint32_t native_legacy_retirement_calls,native_legacy_retired_generation,native_legacy_presented_generation,native_legacy_retired_frames;
volatile uint64_t native_legacy_retired_current,native_legacy_retired_pending;
char native_legacy_properties[4096];
volatile uint32_t native_legacy_client_calls,native_legacy_client_type;
volatile int native_legacy_client_pid,native_legacy_client_status=-1;
volatile uint64_t native_legacy_client_task,native_legacy_client_object;
char native_legacy_client_class[64];
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern int boot_progress_prepare_scanout(void) __attribute__((weak_import));
extern void boot_progress_cancel_scanout(void) __attribute__((weak_import));
extern void boot_progress_stage(const char *) __attribute__((weak_import));
volatile uint32_t native_legacy_prepare_calls,native_legacy_prepare_reason,native_legacy_prepare_attempts;
volatile uint32_t native_legacy_prepare_failures,native_legacy_prepare_retried,native_legacy_prepare_max_attempts;
volatile uint64_t native_legacy_prepare_wait_us;
static uint64_t probeNowUs(void) {uint64_t ns;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000;}
bool native_legacy_prepare_scanout(void) {
    native_legacy_prepare_calls=native_legacy_prepare_calls+1;native_legacy_prepare_reason=0;native_legacy_prepare_attempts=0;
    if (!boot_progress_prepare_scanout) return true;
    if (ml_at_interrupt_context()) {native_legacy_prepare_reason=1;return false;}
    if (!ml_get_interrupts_enabled()) {native_legacy_prepare_reason=2;return false;}
    // Yield to any in-flight diagnostic writer; never spin on a preempted
    // holder or claim a frame that the console can still overwrite.
    const uint64_t began=probeNowUs();
    for (unsigned attempt=0;attempt<100;++attempt) {
        native_legacy_prepare_attempts=attempt+1;
        if (boot_progress_prepare_scanout()) {
            if(attempt) {
                native_legacy_prepare_retried=native_legacy_prepare_retried+1;native_legacy_prepare_wait_us=native_legacy_prepare_wait_us+(probeNowUs()-began);
                if(attempt+1>native_legacy_prepare_max_attempts)native_legacy_prepare_max_attempts=attempt+1;
            }
            return true;
        }
        IOSleep(1);
    }
    native_legacy_prepare_failures=native_legacy_prepare_failures+1;native_legacy_prepare_wait_us=native_legacy_prepare_wait_us+(probeNowUs()-began);
    native_legacy_prepare_reason=3;
    if(boot_progress_cancel_scanout)boot_progress_cancel_scanout();
    return false;
}
// Every exit of the display probes passes here. A probe that did not publish the display (stage 10) says where it stopped, once
// per exit: without the display the OS finds no framebuffer, and the stage is otherwise visible only in memory.
__attribute__((noinline)) void native_legacy_display_checkpoint(void) {
    __asm__ volatile("" ::: "memory");
    if(native_legacy_stage==10)return;
    IOLog("NativeLegacyDisplay: not published: stage %u meta %d init %u surface %d/%u probe %u start %u dt %u scale %d\n",
          native_legacy_stage,native_legacy_meta_status,native_legacy_init_result,native_legacy_surface_status,
          native_legacy_surface_found,native_legacy_probe_match,native_legacy_start_result,native_legacy_dt_attached,
          native_legacy_unit_scale_status);
}
__attribute__((noinline)) void native_legacy_gop_mapping_checkpoint(void) {__asm__ volatile("" ::: "memory");}
__attribute__((noinline)) void native_legacy_client_checkpoint(void) {__asm__ volatile("" ::: "memory");}
void native_legacy_pm_observed(unsigned stage,IOReturn status,unsigned long ordinal) {
    native_legacy_pm_stage=stage;native_legacy_pm_status=status;native_legacy_pm_ordinal=(uint32_t)ordinal;
    native_legacy_pm_calls=native_legacy_pm_calls+1;
    if(stage==3)native_legacy_pm_callbacks=native_legacy_pm_callbacks+1;
}
__attribute__((noinline)) void native_legacy_swap_validation_checkpoint(bool,unsigned,const void *,const void *) {__asm__ volatile("" ::: "memory");}
// Last rejected swap request, copied from the original request layout the validator reads (offsets
// qualified in NativeLegacyDisplay::validateSwap). Observation only; nothing here changes the verdict.
volatile uint32_t native_legacy_swap_accepted_count,native_legacy_swap_rejected_count,native_legacy_rej_reason;
volatile uint64_t native_legacy_rej_surfaces[4];
volatile uint32_t native_legacy_rej_state[3],native_legacy_rej_options[3],native_legacy_rej_size[2],native_legacy_rej_rects[2][4];
char native_legacy_rej_class[32];
volatile uint64_t native_legacy_rej_surface[7];   // width, height, format, planes, stride, allocation, descriptor bytes of the last rejected surface
void native_legacy_surface_rejected(uint64_t width,uint64_t height,uint32_t format,uint32_t planes,uint64_t stride,uint64_t allocation,uint64_t bytes) {
    native_legacy_rej_surface[0]=width;native_legacy_rej_surface[1]=height;native_legacy_rej_surface[2]=format;native_legacy_rej_surface[3]=planes;
    native_legacy_rej_surface[4]=stride;native_legacy_rej_surface[5]=allocation;native_legacy_rej_surface[6]=bytes;
}
// The display's request layout (rectangles, masks, options, dimensions, surfaces); the iPadOS 17 one when the display has none.
extern "C" const unsigned native_legacy_request_layout[6] __attribute__((weak_import));
static void recordRejectedSwap(unsigned reason,const void *request,const void *surface) {
    const unsigned char *bytes=reinterpret_cast<const unsigned char *>(request);
    if(!bytes)return;
    static const unsigned ios17[6]={17,81,792,804,816,2624};
    const unsigned *layout=&native_legacy_request_layout?native_legacy_request_layout:ios17;
    native_legacy_rej_reason=reason;
    uint64_t surfaces[4]={};memcpy(surfaces,bytes+layout[5],sizeof(surfaces));
    for(unsigned i=0;i<4;++i)native_legacy_rej_surfaces[i]=surfaces[i];
    for(unsigned i=0;i<3;++i){uint32_t a=0,b=0;memcpy(&a,bytes+layout[2]+4*i,4);memcpy(&b,bytes+layout[3]+4*i,4);
        native_legacy_rej_state[i]=a;native_legacy_rej_options[i]=b;}
    uint32_t w=0,h=0;memcpy(&w,bytes+layout[4],4);memcpy(&h,bytes+layout[4]+4,4);native_legacy_rej_size[0]=w;native_legacy_rej_size[1]=h;
    const unsigned rectOffsets[2]={layout[0],layout[1]};
    for(unsigned r=0;r<2;++r){uint32_t rect[4]={};memcpy(rect,bytes+rectOffsets[r],sizeof(rect));
        for(unsigned i=0;i<4;++i)native_legacy_rej_rects[r][i]=rect[i];}
    char name[32]={};
    if(surface){const OSObject *object=reinterpret_cast<const OSObject *>(surface);
        const OSMetaClass *meta=object->getMetaClass();const char *cls=meta?meta->getClassName():nullptr;
        if(cls)strlcpy(name,cls,sizeof(name));}
    memcpy(native_legacy_rej_class,name,sizeof(name));
}

enum : unsigned {
    kGeometryExpected = 0, kGeometryRequest = 2, kGeometryRect0 = 4, kGeometryRect1 = 8,
    kGeometryOptions = 12, kGeometryIntent = 14, kGeometryGates = 15, kGeometryWords = 16
};
static uint32_t swapGeometryGeneration, swapGeometryCount;
static uint32_t firstSwapGeometry[kGeometryWords], latestSwapGeometry[kGeometryWords];

void opd2404_note_swap_geometry_rejection(const void *request, uint32_t width, uint32_t height)
{
    if (!&native_legacy_request_layout) return;
    const auto *bytes = static_cast<const uint8_t *>(request);
    const auto *layout = native_legacy_request_layout;
    uint32_t words[kGeometryWords] = {width, height};
    memcpy(words + kGeometryRequest, bytes + layout[4], 2 * sizeof(uint32_t));
    memcpy(words + kGeometryRect0, bytes + layout[0], 4 * sizeof(uint32_t));
    memcpy(words + kGeometryRect1, bytes + layout[1], 4 * sizeof(uint32_t));
    memcpy(words + kGeometryOptions, bytes + layout[3], 2 * sizeof(uint32_t));
    // The original family uses the next word as IOMFBSwapRequestIntent.
    memcpy(words + kGeometryIntent, bytes + layout[3] + 8, sizeof(uint32_t));

    const uint32_t expectedRect[] = {0, 0, width, height};
    auto &gates = words[kGeometryGates];
    if (!width || !height) gates |= 1u << 0;
    if (memcmp(words + kGeometryRect0, expectedRect, sizeof(expectedRect))) gates |= 1u << 1;
    if (memcmp(words + kGeometryRect1, expectedRect, sizeof(expectedRect))) gates |= 1u << 2;
    if (words[kGeometryRequest] != width || words[kGeometryRequest + 1] != height) gates |= 1u << 3;
    for (unsigned i = 0; i < 2; ++i) {
        if (words[kGeometryOptions + i]) gates |= 1u << (4 + i);
    }
    if (words[kGeometryIntent]) gates |= 1u << 6;

    // The framebuffer gate serializes writers. Trace readers can sample without entering that gate.
    __atomic_add_fetch(&swapGeometryGeneration, 1u, __ATOMIC_ACQ_REL);
    const uint32_t count = __atomic_load_n(&swapGeometryCount, __ATOMIC_RELAXED);
    for (unsigned i = 0; i < kGeometryWords; ++i) {
        if (!count) __atomic_store_n(&firstSwapGeometry[i], words[i], __ATOMIC_RELAXED);
        __atomic_store_n(&latestSwapGeometry[i], words[i], __ATOMIC_RELAXED);
    }
    __atomic_store_n(&swapGeometryCount, count + 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&swapGeometryGeneration, 1u, __ATOMIC_RELEASE);
}

static unsigned padFormatSwapGeometry(char *out, size_t room, const char *which, uint32_t count, const uint32_t *words)
{
    const auto *rect0 = words + kGeometryRect0, *rect1 = words + kGeometryRect1;
    const auto *options = words + kGeometryOptions;
    const int length = snprintf(out, room,
        "OPD2404 IOMFB geometry: %s count=%u gates=%02x expected=%u,%u request=%u,%u "
        "rect0=%u,%u,%u,%u rect1=%u,%u,%u,%u options=%08x,%08x intent=%08x\n",
        which, count, words[kGeometryGates], words[kGeometryExpected], words[kGeometryExpected + 1],
        words[kGeometryRequest], words[kGeometryRequest + 1],
        rect0[0], rect0[1], rect0[2], rect0[3], rect1[0], rect1[1], rect1[2], rect1[3],
        options[0], options[1], words[kGeometryIntent]);
    return length > 0 && static_cast<size_t>(length) < room ? static_cast<unsigned>(length) : 0;
}

unsigned opd2404_display_geometry_report(char *out, size_t capacity)
{
    const uint32_t start = __atomic_load_n(&swapGeometryGeneration, __ATOMIC_ACQUIRE);
    const uint32_t count = __atomic_load_n(&swapGeometryCount, __ATOMIC_RELAXED);
    if ((start & 1) || !count) return 0;
    uint32_t first[kGeometryWords], latest[kGeometryWords];
    for (unsigned i = 0; i < kGeometryWords; ++i) {
        first[i] = __atomic_load_n(&firstSwapGeometry[i], __ATOMIC_RELAXED);
        latest[i] = __atomic_load_n(&latestSwapGeometry[i], __ATOMIC_RELAXED);
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (start != __atomic_load_n(&swapGeometryGeneration, __ATOMIC_RELAXED)) return 0;
    unsigned used = padFormatSwapGeometry(out, capacity, "first", count, first);
    if (memcmp(first, latest, sizeof(first)))
        used += padFormatSwapGeometry(out + used, capacity - used, "latest", count, latest);
    return used;
}

// Content statistics of presented frames (copy = kind 0, blank fill = kind 1): the first 32 are kept, with the time
// in seconds since the first frame. A per-frame record shows the animation cadence and when the OS blanks the panel.
#define NATIVE_LEGACY_FRAMES 32
volatile uint32_t native_legacy_frame_count;
volatile uint32_t native_legacy_frame_kind[NATIVE_LEGACY_FRAMES];
volatile uint32_t native_legacy_frame_time[NATIVE_LEGACY_FRAMES];
volatile uint64_t native_legacy_frame_stats[NATIVE_LEGACY_FRAMES][5];
static uint64_t frameEpoch;
void native_legacy_frame_observed(unsigned kind,uint64_t count,uint64_t minx,uint64_t miny,uint64_t maxx,uint64_t maxy) {
    uint32_t n=native_legacy_frame_count;
    uint64_t now,frequency;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(now));__asm__ volatile("mrs %0, cntfrq_el0":"=r"(frequency));
    if(!frameEpoch)frameEpoch=now;
    if(n<NATIVE_LEGACY_FRAMES) {
        native_legacy_frame_kind[n]=kind;
        native_legacy_frame_time[n]=frequency?(uint32_t)((now-frameEpoch)/frequency):0;
        native_legacy_frame_stats[n][0]=count;native_legacy_frame_stats[n][1]=minx;native_legacy_frame_stats[n][2]=miny;
        native_legacy_frame_stats[n][3]=maxx;native_legacy_frame_stats[n][4]=maxy;
    }
    native_legacy_frame_count=n+1;
    if(n<NATIVE_LEGACY_FRAMES)
        printf("sheng-fb: frame %u kind %u: %llu lit pixels in (%llu,%llu)-(%llu,%llu)\n",n,kind,count,minx,miny,maxx,maxy);
}
volatile uint32_t native_legacy_frame_colors[8][4];
volatile uint64_t native_legacy_frame_color_counts[8][4],native_legacy_frame_color_other[8];
// Called right after the matching native_legacy_frame_observed(); fills slot count-1 (or the blank slot).
void native_legacy_frame_colors_observed(const uint32_t *colors,const uint64_t *counts,uint64_t other) {
    uint32_t n=native_legacy_frame_count;
    if(!n || n>8)return;   // dominant colours are kept for the first eight frames only
    n-=1;
    for(unsigned i=0;i<4;++i){native_legacy_frame_colors[n][i]=colors[i];native_legacy_frame_color_counts[n][i]=counts[i];}
    native_legacy_frame_color_other[n]=other;
}
// The life of every accepted swap, from the kernel's side: validated (the client submitted it), offered to the GPU copy (or started on the CPU),
// and retired. Times are microseconds since boot; the last 64 are kept.
struct SwapEvent {uint64_t submitted,offered,done;uint32_t number;};
static SwapEvent swapEvents[64];static uint32_t swapEventCount;
extern "C" void native_legacy_swap_stage(unsigned stage) {
    const uint64_t now=probeNowUs();
    uint32_t total=swapEventCount;
    if(stage==0) {
        SwapEvent &e=swapEvents[total%64];e={now,0,0,total+1};swapEventCount=total+1;return;
    }
    uint32_t first=total>64?total-64:0;
    for(uint32_t i=first;i<total;++i) {
        SwapEvent &e=swapEvents[i%64];
        if(stage==1 && !e.offered && !e.done){e.offered=now;return;}
        if(stage==2 && !e.done){e.done=now;if(!e.offered)e.offered=now;return;}
    }
}
extern "C" unsigned native_legacy_swap_timeline(char *out,unsigned cap) {
    unsigned at=0;out[0]=0;
    uint32_t total=swapEventCount,first=total>40?total-40:0;
    for(uint32_t i=first;i<total && at+90<cap;++i) {
        const SwapEvent &e=swapEvents[i%64];
        uint64_t previous=i>first?swapEvents[(i-1)%64].submitted:e.submitted;
        at+=snprintf(out+at,cap-at,"W%u t=%llu.%03llus +%llums offer=%lldms done=%lldms\n",e.number,(unsigned long long)(e.submitted/1000000),
            (unsigned long long)((e.submitted/1000)%1000),(unsigned long long)((e.submitted-previous)/1000),
            e.offered?(long long)((e.offered-e.submitted)/1000):-1LL,e.done?(long long)((e.done-e.submitted)/1000):-1LL);
    }
    return at;
}
// The display refresh tick (NativeLegacyDisplay, vsync): vsync messages sent, arms, idle stops, late ticks, starts, refresh
// properties reported at that rate, and the rate.
static volatile uint64_t vsyncEvents[6];
static volatile unsigned vsyncHz;
// Each tick event while the diagnostic export holds a ring (BootDiagExport.c kernel.vsync.bin): (mach time << 3) | event, events as above
// (0 armed, 1 sent, 2 idle stop, 3 late, 4 started, 5 refresh reported). native_legacy_vsync_count counts every one.
extern "C" {uint64_t *native_legacy_vsync_ring;volatile uint32_t native_legacy_vsync_count;}
void native_legacy_vsync_observed(unsigned event,unsigned hz) {
    if(event<6)vsyncEvents[event]=vsyncEvents[event]+1;
    vsyncHz=hz;
    if(uint64_t *ring=native_legacy_vsync_ring) {
        const uint32_t n=__atomic_fetch_add(&native_legacy_vsync_count,1u,__ATOMIC_RELAXED);
        ring[n&65535]=(mach_absolute_time()<<3)|(event&7);
    }
}
extern "C" unsigned native_legacy_prepare_report(char *out,unsigned cap) {
    return snprintf(out,cap,"prepare calls=%u failures=%u retried=%u max_attempts=%u waited_ms=%llu vsync hz=%u sent=%llu arms=%llu idle=%llu late=%llu start=%llu refresh=%llu",
        native_legacy_prepare_calls,native_legacy_prepare_failures,native_legacy_prepare_retried,native_legacy_prepare_max_attempts,
        (unsigned long long)(native_legacy_prepare_wait_us/1000),vsyncHz,(unsigned long long)vsyncEvents[1],(unsigned long long)vsyncEvents[0],
        (unsigned long long)vsyncEvents[2],(unsigned long long)vsyncEvents[3],(unsigned long long)vsyncEvents[4],(unsigned long long)vsyncEvents[5]);
}
void native_legacy_swap_validation_observed(bool accepted,unsigned reason,const void *request,const void *surface) {
    if(accepted)native_legacy_swap_stage(0);
    if(accepted)native_legacy_swap_accepted_count=native_legacy_swap_accepted_count+1;
    else {native_legacy_swap_rejected_count=native_legacy_swap_rejected_count+1;recordRejectedSwap(reason,request,surface);}
    native_legacy_swap_validation_calls=native_legacy_swap_validation_calls+1;
    native_legacy_swap_validation_result=accepted;native_legacy_swap_validation_reason=reason;
    native_legacy_swap_request=(uintptr_t)request;native_legacy_swap_surface=(uintptr_t)surface;
    native_legacy_swap_validation_checkpoint(accepted,reason,request,surface);
}
// Time of the pixel copy into the scanout buffer (counter ticks): swaps completed, last/maximum/sum, for the banner.
volatile uint64_t native_legacy_copy_n,native_legacy_copy_last,native_legacy_copy_max,native_legacy_copy_sum,native_legacy_copy_bytes_last,native_legacy_copy_bytes_sum;
void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes) {
    native_legacy_copy_bytes_last=bytes;native_legacy_copy_bytes_sum=native_legacy_copy_bytes_sum+bytes;
    native_legacy_copy_n=native_legacy_copy_n+1;native_legacy_copy_last=ticks;native_legacy_copy_sum=native_legacy_copy_sum+ticks;
    if(ticks>native_legacy_copy_max)native_legacy_copy_max=ticks;
    if(native_legacy_copy_n<=32) {
        uint64_t frequency;__asm__ volatile("mrs %0, cntfrq_el0":"=r"(frequency));
        printf("sheng-fb: copy %u: %llu bytes in %llu us\n",(unsigned)native_legacy_copy_n,bytes,frequency?ticks*1000000/frequency:0);
    }
}
static uint32_t scanoutGeneration;
static IOLock *captureLoopLock;
static IOWorkLoop *captureLoop;

static void padSetCaptureLoop(IOWorkLoop *loop)
{
    auto *lock = __atomic_load_n(&captureLoopLock, __ATOMIC_ACQUIRE);
    if (!lock) {
        if (!loop) return;
        auto *created = IOLockAlloc();
        if (!created) return;
        if (__atomic_compare_exchange_n(&captureLoopLock, &lock, created, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) lock = created;
        else IOLockFree(created);
    }
    if (loop) loop->retain();
    IOLockLock(lock);
    auto *previous = captureLoop;
    captureLoop = loop;
    IOLockUnlock(lock);
    if (previous) previous->release();
}
extern "C" { uint32_t opd2404_flip_stats[5]; uint32_t opd2404_panel_mode[4] = {0, 60, 0, 0}; }
extern "C" { uint32_t opd2404_pack_workers[2]; }
extern "C" { uint32_t opd2404_bgra_workers[2]; }
extern "C" { uint32_t opd2404_latch_poll[2]; }
extern "C" { uint32_t opd2404_source_views[4]; }
extern "C" { uint64_t opd2404_gop_flush_stats[5]; }
extern "C" { uint32_t opd2404_direct_latches; }
extern "C" { uint32_t opd2404_display_cadence[11]; }
extern "C" { unsigned opd2404_display_queue_events[3]; }
extern "C" { uint64_t opd2404_present_us[2]; }
extern "C" { uint32_t opd2404_dpu_interrupts[5]; }
extern "C" { uint32_t opd2404_vblank_stats[6]; }
static const uintptr_t *packedScanout;
static uintptr_t directScanout;
static unsigned packedPitch;
extern "C" { uint64_t opd2404_scanout_clean_bytes; }
extern "C" { uint32_t opd2404_scanout_clean_frames[3]; }
extern "C" { uint64_t opd2404_clean_frames[2], opd2404_clean_ns[2], opd2404_clean_worker_chunks, opd2404_clean_total_chunks, opd2404_clean_skipped_gpu, opd2404_clean_skipped_uncached, opd2404_direct_page_attr; }
extern "C" void opd2404_clean_scanout(uintptr_t address, unsigned bytes)
{
    // The four DPU pipes only read this validated BGRA surface. The GPU fence
    // has retired, and this retained view spans the entire pitched frame.
    clean_dcache64(address, bytes, false);
    __atomic_fetch_add(&opd2404_scanout_clean_bytes, bytes, __ATOMIC_RELAXED);
}
extern "C" void opd2404_scanout_latched(const uintptr_t *base, unsigned pitch, uintptr_t linear)
{
    packedScanout = base;
    packedPitch = pitch;
    directScanout = linear;
}
extern "C" void opd2404_scanout_unavailable(IOService *owner)
{
    if ((uintptr_t)owner != native_legacy_object) return;
    opd2404_scanout_latched(nullptr, 0, 0);
    native_legacy_gop_virtual = 0;
    __atomic_store_n(&scanoutGeneration, 0, __ATOMIC_RELEASE);
    padSetCaptureLoop(nullptr);
}
__attribute__((noinline)) void native_legacy_transfer_observed(IOReturn status,const void *request,uint64_t bytes) {
    native_legacy_transfer_calls=native_legacy_transfer_calls+1;
    if (status == kIOReturnSuccess) {
        __atomic_add_fetch(&scanoutGeneration, 1, __ATOMIC_RELEASE);
        native_legacy_swap_stage(2);
    }
    native_legacy_transfer_status=status;native_legacy_transfer_request=(uintptr_t)request;native_legacy_transfer_bytes=bytes;
    if(status!=kIOReturnSuccess && boot_progress_stage) {
        char message[120];snprintf(message,sizeof(message),"DISPLAY COPY FAILED status=%08x prepare=%u tries=%u",
          (unsigned)status,native_legacy_prepare_reason,native_legacy_prepare_attempts);
        boot_progress_stage(message);
    }
}
bool native_legacy_gpu_offer(void *display,IOMemoryDescriptor *memory,uint64_t stride,uint32_t width,uint32_t height,uint32_t format) {
    return gpuHandoffPresenter && native_gop_gpu_offer(gpuHandoffPresenter,display,memory,stride,width,height,format);
}
void native_legacy_gpu_fallback_observed(int status) {
    native_legacy_gpu_last_status=(uint32_t)status;native_legacy_gpu_fallbacks=native_legacy_gpu_fallbacks+1;
}
__attribute__((noinline)) void native_legacy_retirement_observed(IOService *display) {
    if ((uintptr_t)display != native_legacy_object) panic("OPD2404 framebuffer: wrong swap owner");
    // Count the completed original lifecycle call; do not read old private offsets.
    native_legacy_retirement_calls = native_legacy_retirement_calls + 1;
}
// The display object's properties as they are now (the registration copy above predates setDisplayRefreshProperties and the rest): for the
// UFS log. Returns the bytes written (NUL-terminated).
extern "C" unsigned native_legacy_properties_now(char *out,unsigned cap) {
    if(!out || !cap)return 0;
    out[0]=0;
    IOService *display=reinterpret_cast<IOService *>(native_legacy_object);
    if(!display)return 0;
    OSSerialize *xml=OSSerialize::withCapacity(8192);
    unsigned size=0;
    if(xml && display->serializeProperties(xml)) {
        size=xml->getLength();if(size>=cap)size=cap-1;
        memcpy(out,xml->text(),size);out[size]=0;
    }
    OSSafeReleaseNULL(xml);
    return size;
}

// The original macOS write_power_infos method names these two words.
static constexpr size_t kControllerPowerOffset = 0x21d4;
static constexpr size_t kPanelPowerOffset = 0x21d8;
static uint32_t apiPowerRequests[3];
static bool logicalDisplayAsleep;

extern "C" void opd2404_touch_display_changed(void) __attribute__((weak_import));

void opd2404_gop_set_asleep(bool asleep)
{
    if (__atomic_exchange_n(&logicalDisplayAsleep, asleep, __ATOMIC_ACQ_REL) != asleep &&
        opd2404_touch_display_changed) {
        opd2404_touch_display_changed();
    }
}

bool opd2404_dpu_overlap_disabled_for_boot()
{
    unsigned disabled = 0;
    return PE_get_default("opd2404-dpu-no-overlap", &disabled, sizeof(disabled)) && disabled == 1;
}

bool opd2404_gop_asleep()
{
    return __atomic_load_n(&logicalDisplayAsleep, __ATOMIC_ACQUIRE);
}

void opd2404_note_gop_power_request(unsigned long ordinal)
{
    __atomic_fetch_add(&apiPowerRequests[ordinal < 2 ? ordinal : 2], 1u, __ATOMIC_RELAXED);
}

struct PadConsoleSnapshot {
    int active, login, screenLock, ioLock;
};

static PadConsoleSnapshot padReadConsole()
{
    // IOService::updateConsoleUsers publishes these native WindowServer and
    // IOKit states at the registry root. Read only booleans for the active seat.
    auto *root = IORegistryEntry::getRegistryRoot();
    auto *users = root->copyProperty("IOConsoleUsers");
    auto *lock = root->copyProperty("IOConsoleLocked");
    const auto *sessions = OSDynamicCast(OSArray, users);
    auto boolean = [](const OSObject *value) -> int {
        if (value == kOSBooleanTrue) return 1;
        if (value == kOSBooleanFalse) return 0;
        return -1;
    };
    int active = sessions ? 0 : -1, login = -1, screenLock = -1;
    for (unsigned i = 0; sessions && i < sessions->getCount(); ++i) {
        const auto *session = OSDynamicCast(OSDictionary, sessions->getObject(i));
        if (!session || session->getObject("kCGSSessionOnConsoleKey") != kOSBooleanTrue) continue;
        active = 1;
        login = boolean(session->getObject("kCGSessionLoginDoneKey"));
        // IOService::updateConsoleUsers treats an absent session lock key as
        // unlocked. The registry root's IOConsoleLocked is checked separately.
        const OSObject *locked = session->getObject("CGSSessionScreenIsLocked");
        screenLock = locked ? boolean(locked) : 0;
        break;
    }
    PadConsoleSnapshot snapshot{active, login, screenLock, boolean(lock)};
    OSSafeReleaseNULL(users);
    OSSafeReleaseNULL(lock);
    return snapshot;
}

// 0 unknown, 1 locked, 2 explicitly unlocked active login, 3 display asleep.
int opd2404_capture_console_state(uint32_t *generation)
{
    const auto state = padReadConsole();
    *generation = __atomic_load_n(&scanoutGeneration, __ATOMIC_ACQUIRE);
    if (opd2404_gop_asleep()) return 3;
    if (state.screenLock == 1 || state.ioLock == 1) return 1;
    if (state.active == 1 && state.login == 1 && state.screenLock == 0 && state.ioLock == 0) return 2;
    return 0;
}

extern "C" unsigned opd2404_display_power_report(char *out, size_t capacity)
{
    const auto *display = reinterpret_cast<const unsigned char *>(activeLegacyDisplay);
    if (!display) return 0;
    uint32_t controller, panel;
    memcpy(&controller, display + kControllerPowerOffset, sizeof(controller));
    memcpy(&panel, display + kPanelPowerOffset, sizeof(panel));
    const auto state = padReadConsole();
    const int n = snprintf(out, capacity,
        "OPD2404 display-power: off=%u on=%u other=%u stage=%u ordinal=%u rc=%08x controller=%u panel=%u active_seat=%d login_done=%d screen_locked=%d io_locked=%d\n",
        __atomic_load_n(&apiPowerRequests[0], __ATOMIC_RELAXED),
        __atomic_load_n(&apiPowerRequests[1], __ATOMIC_RELAXED),
        __atomic_load_n(&apiPowerRequests[2], __ATOMIC_RELAXED),
        native_legacy_pm_stage, native_legacy_pm_ordinal, static_cast<unsigned>(native_legacy_pm_status),
        controller, panel, state.active, state.login, state.screenLock, state.ioLock);
    return n > 0 && static_cast<size_t>(n) < capacity ? static_cast<unsigned>(n) : 0;
}

void opd2404_note_gop_power_on(void *framebuffer)
{
    // The firmware-owned controller is already scanning the validated primary GOP mode.
    auto *object = static_cast<unsigned char *>(framebuffer);
    const uint32_t on = 1;
    memcpy(object + kControllerPowerOffset, &on, sizeof on);
    memcpy(object + kPanelPowerOffset, &on, sizeof on);
}

extern "C" unsigned opd2404_framebuffer_mode_report(char *out, size_t capacity)
{
    auto *display = activeLegacyDisplay;
    if (!display)
        return 0;
    auto *timings = display->copyProperty("TimingElements");
    auto *colors = display->copyProperty("ColorElements");
    auto *mode = display->copyProperty("DPTimingModeId");
    const auto *timingList = OSDynamicCast(OSArray, timings);
    const auto *colorList = OSDynamicCast(OSArray, colors);
    const auto *activeMode = OSDynamicCast(OSNumber, mode);
    const auto *object = reinterpret_cast<const unsigned char *>(display);
    uint32_t controllerPower = 0, panelPower = 0;
    memcpy(&controllerPower, object + kControllerPowerOffset, sizeof controllerPower);
    memcpy(&panelPower, object + kPanelPowerOffset, sizeof panelPower);
    const int length = snprintf(out, capacity,
        "OPD2404 IOMFB mode: attrs=%u timing=%u color=%u active=%u uuid=%u edid=%u vsync=%llu:%llu:%llu pm=%u:%u:%08x controller=%u panel=%u hz=%u refresh_calls=%llu published=%u\n",
        display->propertyExists("DisplayAttributes") ? 1u : 0u,
        timingList ? timingList->getCount() : 0,
        colorList ? colorList->getCount() : 0,
        activeMode ? activeMode->unsigned32BitValue() : 0,
        display->propertyExists("IOMFBUUID") ? 1u : 0u,
        display->propertyExists("NativeDisplayEDID") ? 1u : 0u,
        static_cast<unsigned long long>(vsyncEvents[4]), static_cast<unsigned long long>(vsyncEvents[0]),
        static_cast<unsigned long long>(vsyncEvents[1]), native_legacy_pm_stage, native_legacy_pm_ordinal,
        static_cast<unsigned>(native_legacy_pm_status), controllerPower, panelPower, vsyncHz,
        static_cast<unsigned long long>(vsyncEvents[5]), display->propertyExists("IOMFBDisplayRefresh") ? 1u : 0u);
    OSSafeReleaseNULL(timings);
    OSSafeReleaseNULL(colors);
    OSSafeReleaseNULL(mode);
    if (length <= 0 || static_cast<size_t>(length) >= capacity) return 0;
    if (native_legacy_rej_reason != 4) return static_cast<unsigned>(length);
    const size_t remaining = capacity - length;
    const int surfaceLength = snprintf(out + length, remaining,
        "OPD2404 IOMFB surface: reject=4 size=%llux%llu fourcc=%08x planes=%u stride=%llu allocation=%llu descriptor=%llu\n",
        static_cast<unsigned long long>(native_legacy_rej_surface[0]),
        static_cast<unsigned long long>(native_legacy_rej_surface[1]),
        static_cast<unsigned>(native_legacy_rej_surface[2]), static_cast<unsigned>(native_legacy_rej_surface[3]),
        static_cast<unsigned long long>(native_legacy_rej_surface[4]),
        static_cast<unsigned long long>(native_legacy_rej_surface[5]),
        static_cast<unsigned long long>(native_legacy_rej_surface[6]));
    return static_cast<unsigned>(length + (surfaceLength > 0 && static_cast<size_t>(surfaceLength) < remaining ?
                                            surfaceLength : 0));
}

extern "C" bool opd2404_capture_scanout(uint16_t *pixels, size_t capacity,
    uint16_t width, uint16_t *height, uint32_t *frame)
{
    const uint32_t generation = __atomic_load_n(&scanoutGeneration, __ATOMIC_ACQUIRE);
    if (!generation || generation == *frame || !width)
        return false;
    auto *lock = __atomic_load_n(&captureLoopLock, __ATOMIC_ACQUIRE);
    if (!lock) return false;
    IOLockLock(lock);
    auto *loop = captureLoop;
    if (loop) loop->retain();
    IOLockUnlock(lock);
    if (!loop)
        return false;
    struct Capture {
        uint16_t *pixels;
        size_t capacity;
        uint16_t width;
        uint16_t *height;
        uint32_t *frame;
        IOWorkLoop *loop;
        IOLock *lock;
    } capture{pixels, capacity, width, height, frame, loop, lock};
    const IOReturn result = loop->runAction([](OSObject *, void *context, void *, void *, void *) -> IOReturn {
        const auto &capture = *static_cast<const Capture *>(context);
        IOLockLock(capture.lock);
        const bool active = captureLoop == capture.loop;
        IOLockUnlock(capture.lock);
        const uint32_t generation = __atomic_load_n(&scanoutGeneration, __ATOMIC_ACQUIRE);
        PE_Video video{};
        if (!active || !generation || generation == *capture.frame || !native_legacy_gop_virtual ||
            PE_current_console(&video) || video.v_depth != 32 || video.v_rotate ||
            video.v_baseAddr != native_legacy_gop_physical || !video.v_width || !video.v_height ||
            video.v_width != native_legacy_gop_width || video.v_height != native_legacy_gop_height ||
            video.v_rowBytes < video.v_width * 4 || (video.v_rowBytes & 3) ||
            video.v_height > native_legacy_gop_bytes / video.v_rowBytes)
            return kIOReturnNotReady;
        const uint64_t rows = (capture.width * video.v_height + video.v_width / 2) / video.v_width;
        if (!rows || rows > UINT16_MAX || rows * capture.width > capture.capacity / sizeof(*capture.pixels))
            return kIOReturnNoSpace;
        const unsigned stride = packedScanout || directScanout ? packedPitch : video.v_rowBytes;
        const uintptr_t linear = directScanout ? directScanout : native_legacy_gop_virtual;
        if (directScanout) {
            // The CPU is now a reader of pixels that the GPU may have replaced.
            // The display workloop holds the same live view through the copy.
            const uint64_t visible = uint64_t(stride) * video.v_height;
            if (visible > UINT32_MAX) return kIOReturnBadArgument;
            flush_dcache64(directScanout, static_cast<unsigned>(visible), false);
        }
        for (uint64_t y = 0; y < rows; ++y) {
            const unsigned row = y * video.v_height / rows;
            const auto *source = reinterpret_cast<const volatile uint8_t *>(packedScanout ?
                packedScanout[row / 256] + (row % 256) * stride : linear + row * stride);
            auto *dest = capture.pixels + y * capture.width;
            for (uint64_t x = 0; x < capture.width; ++x) {
                const auto *pixel = source + (x * video.v_width / capture.width) * (packedScanout ? 3 : 4);
                const uint32_t bgrx = pixel[0] | (uint32_t(pixel[1]) << 8) | (uint32_t(pixel[2]) << 16);
                dest[x] = static_cast<uint16_t>(((bgrx >> 8) & 0xf800) |
                    ((bgrx >> 5) & 0x07e0) | ((bgrx >> 3) & 0x001f));
            }
        }
        *capture.height = static_cast<uint16_t>(rows);
        *capture.frame = generation;
        return kIOReturnSuccess;
    }, nullptr, &capture);
    loop->release();
    return result == kIOReturnSuccess;
}

void native_legacy_registration_observed(IOService *display) {
    native_legacy_registration_calls=native_legacy_registration_calls+1;
    OSSerialize *xml=OSSerialize::withCapacity(2048);
    if(xml && display->serializeProperties(xml)) {
        unsigned size=xml->getLength();if(size>=sizeof(native_legacy_properties))size=sizeof(native_legacy_properties)-1;
        memcpy(native_legacy_properties,xml->text(),size);native_legacy_properties[size]=0;native_legacy_properties_length=size;
    }
    OSSafeReleaseNULL(xml);
}
void native_legacy_client_enter(task_t task,uint32_t type) {
    native_legacy_client_calls=native_legacy_client_calls+1;native_legacy_client_task=(uintptr_t)task;
    native_legacy_client_type=type;native_legacy_client_pid=task?proc_pid((proc_t)get_bsdtask_info(task)):0;
}
void native_legacy_client_observed(IOReturn status,IOUserClient *client) {
    native_legacy_client_status=status;native_legacy_client_object=(uintptr_t)client;
    if(client)strlcpy(native_legacy_client_class,client->getMetaClass()->getClassName(),sizeof(native_legacy_client_class));
    native_legacy_client_checkpoint();
}
__attribute__((noinline)) bool native_legacy_gop_mapping_observed(IOService *object,IOMemoryMap *mapping,uint32_t width,uint32_t height) {
    if((uintptr_t)object!=native_legacy_object)panic("NativeLegacyDisplay: wrong mapping owner");
    native_legacy_gop_map=(uintptr_t)mapping;native_legacy_gop_virtual=mapping->getVirtualAddress();
    native_legacy_gop_physical=mapping->getPhysicalAddress();native_legacy_gop_bytes=mapping->getLength();
    native_legacy_gop_width=width;native_legacy_gop_height=height;
    padSetCaptureLoop(object->getWorkLoop());
    if(boot_progress_pulse_anchor && !diagnosticAnchorMapping) {
        PE_Video anchorVideo={};
        if(!PE_current_console(&anchorVideo) && anchorVideo.v_depth==32 &&
           anchorVideo.v_rowBytes<=65536 &&
           anchorVideo.v_width==width && anchorVideo.v_height==height &&
           anchorVideo.v_baseAddr==mapping->getPhysicalAddress() && !anchorVideo.v_rotate) {
            mapping->retain();
            if(boot_progress_pulse_anchor(mapping->getVirtualAddress(),mapping->getLength(),width,height,
                (unsigned)anchorVideo.v_rowBytes))diagnosticAnchorMapping=mapping;
            else mapping->release();
        }
    }
    native_legacy_gop_mapping_checkpoint();
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    unsigned apiPower = 0, logicalPm = 0;
    if (PE_parse_boot_argn("opd2404-framebuffer-power", &apiPower, sizeof(apiPower)) && apiPower == 1 &&
        PE_parse_boot_argn("offline-legacy-pm", &logicalPm, sizeof(logicalPm)) && logicalPm == 1) {
        constexpr size_t kMacApiPowerEnabled = 0x8c;
        static_assert(kMacApiPowerEnabled >= sizeof(IOService), "Power capability belongs to the original framebuffer");
        // The original macOS user client uses this capability to dispatch the
        // backend's existing logical PM path. The firmware still owns panel power.
        reinterpret_cast<uint8_t *>(object)[kMacApiPowerEnabled] = 1;
    }
#endif
    unsigned enabled=0;PE_parse_boot_argn("offline-legacy-unit-scale",&enabled,sizeof(enabled));
    if(!enabled)return true;
    native_legacy_unit_scale_calls=native_legacy_unit_scale_calls+1;native_legacy_unit_scale_status=1;
    unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
    PE_Video video={};
    // The value is the UI scale: logical points = actual scanout pixels / scale (1..3). It changes
    // only the published display-scale; the scanout copy still moves one actual pixel per pixel.
    if(enabled<1 || enabled>3 || phase!=4 || unitScaleChosen || PE_current_console(&video) ||
       video.v_width!=width || video.v_height!=height || video.v_rotate ||
       mapping->getPhysicalAddress()!=video.v_baseAddr)return false;
    // Explicit offline UI policy: `enabled` actual GOP scanout pixels per logical
    // point in each direction (1 = native pixels). This is not physical pixel density,
    // panel timing, an Apple device identity or a synthesized mode list.
    unitScaleChosen=IORegistryEntry::fromPath("/chosen",gIODTPlane);
    if(!unitScaleChosen || !publishOrMatchWord(unitScaleChosen,"display-scale",enabled,unitScaleAdded) ||
       !publishOrMatchWord(unitScaleChosen,"display-rotation",video.v_rotate,unitRotationAdded)) {
        finishUnitScalePolicy(false);return false;
    }
    OSData *scale=OSDynamicCast(OSData,unitScaleChosen->getProperty("display-scale"));
    OSData *rotation=OSDynamicCast(OSData,unitScaleChosen->getProperty("display-rotation"));
    uint32_t actualScale=0,actualRotation=0;
    if(!scale || !rotation || scale->getLength()!=4 || rotation->getLength()!=4) {
        finishUnitScalePolicy(false);return false;
    }
    memcpy(&actualScale,scale->getBytesNoCopy(),4);memcpy(&actualRotation,rotation->getBytesNoCopy(),4);
    native_legacy_chosen_scale=actualScale;native_legacy_chosen_rotation=actualRotation;
    native_legacy_unit_scale_status=actualScale==enabled && actualRotation==video.v_rotate?0:2;
    if(native_legacy_unit_scale_status){finishUnitScalePolicy(false);return false;}
    return true;
}
__attribute__((noreturn,noinline)) void native_legacy_backend_guard(unsigned slot,void *object,void *caller) {
    native_legacy_guard_slot=slot;native_legacy_guard_object=(uintptr_t)object;native_legacy_guard_caller=(uintptr_t)caller;
    panic("NativeLegacyDisplay: leaf=%u caller=%llx stage=%u PM=%u swap=%u/%u copy=%08x bytes=%llu retire=%u handoff=%u/%u",
      slot,(uint64_t)(uintptr_t)caller,native_legacy_stage,native_legacy_pm_stage,
      native_legacy_swap_validation_result,native_legacy_swap_validation_reason,
      (unsigned)native_legacy_transfer_status,native_legacy_transfer_bytes,native_legacy_retirement_calls,
      native_legacy_prepare_reason,native_legacy_prepare_attempts);
}
void native_legacy_display_probe(void);
void native_legacy_display_probe(void) {
    // The registration path and optional original-userclient inspection both
    // reach this boot-thread entry. Run class constructors only once; a second
    // postModLoad would attempt to register the same metaclasses again.
    if(native_legacy_stage)return;
    native_legacy_stage=1;void *handle=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if(!handle){native_legacy_display_checkpoint();return;}
    native_legacy_display_static_init();native_gop_presenter_static_init();native_legacy_meta_status=OSMetaClass::postModLoad(handle);
    if(native_legacy_meta_status){native_legacy_display_checkpoint();return;}
    // The object has no scanout resource yet. Validate the live mode when
    // the late hook attaches the framebuffer after IOSurface becomes available.
    native_legacy_stage=2;
    IOService *display=native_legacy_display_allocate();native_legacy_object=(uintptr_t)display;
    if(!display){native_legacy_display_checkpoint();return;}
    native_legacy_stage=3;native_legacy_init_result=display->init();
    unsigned phase=1;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
    if(native_legacy_init_result && (phase==2 || phase==3 || phase==4)) {
        // IOSurface matches the real IOBSD resource, published by bsd_autoconf.
        // Retain this actual object until that normal lifecycle boundary.
        pendingLegacyDisplay=display;return;
    }
    native_legacy_stage=7;display->release();native_legacy_released=1;native_legacy_stage=8;
    native_legacy_display_checkpoint();
}
extern "C" void sheng_software_aes_probe(void) __attribute__((weak_import));
extern "C" void native_keystore_probe(void) __attribute__((weak_import));
extern "C" void opd2404_timesync_interface_probe(void) __attribute__((weak_import));
extern "C" void opd2404_power_button_start(IOService *) __attribute__((weak_import));
extern "C" void opd2404_backlight_service_start(void) __attribute__((weak_import));
extern "C" void opd2404_platform_sleep_start(void) __attribute__((weak_import));
extern "C" void opd2404_charger_start() __attribute__((weak_import));
extern "C" void opd2404_cpufreq_start(void) __attribute__((weak_import));
extern "C" void opd2404_thermal_start(void) __attribute__((weak_import));
extern "C" void opd2404_audio_start(void) __attribute__((weak_import));
extern "C" void opd2404_camera_start(void) __attribute__((weak_import));
extern "C" void opd2404_usb_start(void) __attribute__((weak_import));
extern "C" void opd2404_publish_monotonic_clock() __attribute__((weak_import));
void native_legacy_display_late_probe(void) {
    // Calendar initialization has already selected the board's wake clock.
    if (opd2404_publish_monotonic_clock) opd2404_publish_monotonic_clock();
    if (opd2404_charger_start) opd2404_charger_start();
    if (opd2404_cpufreq_start) opd2404_cpufreq_start();
    if (opd2404_thermal_start) opd2404_thermal_start();
    if (opd2404_audio_start) opd2404_audio_start();
    if (opd2404_camera_start) opd2404_camera_start();
    if (opd2404_usb_start) opd2404_usb_start();
    if (sheng_software_aes_probe)
        sheng_software_aes_probe();
    if (native_keystore_probe)
        native_keystore_probe();
    if (opd2404_timesync_interface_probe)
        opd2404_timesync_interface_probe();
    IOService *display=pendingLegacyDisplay;if(!display){native_legacy_display_checkpoint();return;}pendingLegacyDisplay=nullptr;
    native_legacy_surface_status=OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    // The IOSurface root service: iOS and iPadOS name it IOCoreSurfaceRoot; macOS leaves it unnamed, so its name is its class,
    // IOSurfaceRoot. IONameMatch takes either.
    OSDictionary *matching=OSDictionary::withCapacity(1);
    {
        const OSObject *names[]={OSString::withCString("IOCoreSurfaceRoot"),OSString::withCString("IOSurfaceRoot")};
        OSArray *list=names[0] && names[1]?OSArray::withObjects(names,2):nullptr;
        if(!matching || !list || !matching->setObject(gIONameMatchKey,list))OSSafeReleaseNULL(matching);
        OSSafeReleaseNULL(list);
        for(const OSObject *name:names)if(name)name->release();
    }
    IOService *surface=matching?IOService::waitForMatchingService(matching,5000000000ULL):nullptr;
    native_legacy_surface_found=surface!=nullptr;OSSafeReleaseNULL(surface);OSSafeReleaseNULL(matching);
    PE_Video video={};
    if(!native_legacy_surface_status && native_legacy_surface_found && !PE_current_console(&video)
        && video.v_baseAddr && video.v_width && video.v_height && video.v_depth==32
        && !video.v_rotate && video.v_width<=16384 && video.v_height<=16384
        && video.v_rowBytes>=video.v_width*4 && video.v_rowBytes<=UINT64_MAX/video.v_height) {
        native_legacy_video_base=video.v_baseAddr;native_legacy_video_bytes=video.v_rowBytes*video.v_height;
        // A real firmware framebuffer resource, with addresses and extent
        // obtained from the actual GOP handoff. It has no invented compatible,
        // display list, panel timing, GPU/fence completion or vendor registers.
        // A plain service: an IOPlatformDevice expects the platform expert as its provider (compareName calls it), not the resources.
        native_legacy_stage=4;IOService *nub=new IOService;
        native_legacy_nub=(uintptr_t)nub;bool nubAttached=false,nubStarted=false,attached=false,started=false;
        IORegistryEntry *displayTreeParent=nullptr;bool dtAttached=false;
        IOService *parent=IOService::getResourceService();
        IODeviceMemory *memory=IODeviceMemory::withRange(video.v_baseAddr,video.v_rowBytes*video.v_height);
        OSArray *ranges=OSArray::withCapacity(1);
        if(nub && memory && ranges && parent && nub->init()) {
            ranges->setObject(memory);nub->setDeviceMemory(ranges);nub->setName("NativeGOPFramebuffer");
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
            // This tablet reports 304.225 x 304.8 physical dpi in stock Android.
            // The scalar OS interface uses the rounded mean (305 dpi).
            {
                const uint32_t dotsPerInch=305;
                if(OSData *pitch=OSData::withBytes(&dotsPerInch,sizeof(dotsPerInch))){nub->setProperty("dot-pitch",pitch);pitch->release();}
            }
#endif
            nubAttached=nub->attach(parent);if(nubAttached)nubStarted=nub->start(parent);
            if(nubStarted) {
                unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
                if(phase==4) {
                    // This is the actually implemented GOP display subsystem,
                    // attached to its real firmware framebuffer memory resource.
                    // No Apple/vendor compatible or panel timing is supplied.
                    displayTreeParent=IORegistryEntry::fromPath("/arm-io",gIODTPlane);
                    const char type[]="display-subsystem";OSData *data=OSData::withBytes(type,sizeof(type));
                    if(displayTreeParent && data && nub->setProperty("device_type",data)) {
                        nub->setName("gop-display",gIODTPlane);dtAttached=nub->attachToParent(displayTreeParent,gIODTPlane);
                    }
                    OSSafeReleaseNULL(data);native_legacy_dt_attached=dtAttached;
                }
                if(phase==3) {
                    IOService *presenter=native_gop_presenter_create();bool presenterAttached=false;
                    if(presenter && presenter->init() && (presenterAttached=presenter->attach(nub)) && presenter->start(nub)) {
                        // Explicit own transport service only. The incomplete
                        // original framebuffer backend is never published.
                        activeGOPPresenter=presenter;activeGOPNub=nub;nub=nullptr;nubAttached=false;nubStarted=false;
                    } else {if(presenterAttached)presenter->detach(nub);OSSafeReleaseNULL(presenter);}
                } else {
                    SInt32 score=0;native_legacy_probe_match=(phase!=4 || dtAttached) && display->probe(nub,&score)==display;
                    if(native_legacy_probe_match)attached=display->attach(nub);
                    if(attached){native_legacy_stage=5;started=display->start(nub);native_legacy_start_result=started;}
                    if(started && phase==4) {
                        activeLegacyDisplay=display;activeGOPNub=nub;native_legacy_stage=10;
                        if (opd2404_power_button_start) opd2404_power_button_start(display);
                        if (opd2404_backlight_service_start) opd2404_backlight_service_start();
                        if (opd2404_platform_sleep_start) opd2404_platform_sleep_start();
                        {
                            unsigned gpu=0;PE_parse_boot_argn("fb-gpu",&gpu,sizeof gpu);
                            if(gpu==1) {
                                IOService *handoff=native_gop_presenter_create();
                                // Not a child of the display subsystem's node: the original display code enumerates that node's children (int-075/077:
                                // SpringBoard found no display and crashed with the presenter attached there, registered or not).
                                IOService *home=IOService::getResourceService();
                                bool handoffAttached=false;
                                if(handoff && home)native_gop_presenter_set_source(handoff,nub);
                                if(handoff && home && handoff->init() && (handoffAttached=handoff->attach(home)) && handoff->start(home))gpuHandoffPresenter=handoff;
                                else {if(handoffAttached)handoff->detach(home);OSSafeReleaseNULL(handoff);}
                            }
                        }
                        finishUnitScalePolicy(true);
                        OSSafeReleaseNULL(displayTreeParent);
                        native_legacy_display_checkpoint();return;
                    }
                }
            }
        }
        native_legacy_stage=6;finishUnitScalePolicy(false);
        if(started)display->stop(nub);if(attached)display->detach(nub);
        if(dtAttached)nub->detachFromParent(displayTreeParent,gIODTPlane);
        if(nubStarted)nub->stop(parent);if(nubAttached)nub->detach(parent);
        OSSafeReleaseNULL(ranges);OSSafeReleaseNULL(memory);OSSafeReleaseNULL(nub);
        OSSafeReleaseNULL(displayTreeParent);
    }
    native_legacy_stage=7;display->release();native_legacy_released=1;native_legacy_stage=8;
    native_legacy_display_checkpoint();
}
}
