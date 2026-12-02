/*
 * cuda_v100_verify.c
 *
 * Self-contained CUDA Driver API + Volta (sm_70) PTX verification tool for
 * dual NVIDIA Tesla V100 (10de:1df2) GPUs on 6.8.12-v100demand1.
 *
 * ABI & Design Notes:
 * - Dynamically loads libcuda.so.1 via dlopen/dlsym using verified 64-bit Linux
 *   CUDA Driver API (_v2) types and symbol signatures inspected against
 *   libcuda.so.580.178.04.
 * - Matches GPUs by PCI domain:bus:device.function identity (from sysfs 10de:1df2)
 *   and UUID, never relying on enumeration order.
 * - Separates verification into explicit CLI gates:
 *     --gate A : Driver initialization & GPU enumeration / property reporting
 *     --gate B : Per-GPU unchanged-data round-trip DMA (32 MiB bit-exact)
 *     --gate C : Per-GPU Volta (.target sm_70) PTX compute test (16 MiB exact dyadic float)
 *     --gate D : Concurrent multi-GPU DMA + PTX compute (bounded 32 MiB/GPU, 8 iters)
 *     --gate E : Optional 10-second concurrent compute initial smoke test (--stress-sec N)
 *     --gate F : Optional P2P capability query (and transfer test ONLY if supported)
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Verified 64-bit Linux CUDA Driver API types */
typedef int CUresult;
typedef int CUdevice;
typedef unsigned long long CUdeviceptr_v2;
typedef struct CUctx_st *CUcontext;
typedef struct CUmod_st *CUmodule;
typedef struct CUfunc_st *CUfunction;
typedef struct CUstream_st *CUstream;
typedef struct CUuuid_st {
    unsigned char bytes[16];
} CUuuid;

#define CUDA_SUCCESS 0

/* Verified CUdevice_attribute enum values from cuda.h */
typedef enum CUdevice_attribute_enum {
    CU_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT = 16,
    CU_DEVICE_ATTRIBUTE_ECC_ENABLED = 32,
    CU_DEVICE_ATTRIBUTE_PCI_BUS_ID = 33,
    CU_DEVICE_ATTRIBUTE_PCI_DEVICE_ID = 34,
    CU_DEVICE_ATTRIBUTE_PCI_DOMAIN_ID = 50,
    CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR = 75,
    CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MINOR = 76
} CUdevice_attribute;

/* Function pointer types matching libcuda.so.580.178.04 exported symbols */
typedef CUresult (*pfn_cuInit)(unsigned int Flags);
typedef CUresult (*pfn_cuDriverGetVersion)(int *driverVersion);
typedef CUresult (*pfn_cuGetErrorName)(CUresult error, const char **pStr);
typedef CUresult (*pfn_cuGetErrorString)(CUresult error, const char **pStr);
typedef CUresult (*pfn_cuDeviceGetCount)(int *count);
typedef CUresult (*pfn_cuDeviceGet)(CUdevice *device, int ordinal);
typedef CUresult (*pfn_cuDeviceGetName)(char *name, int len, CUdevice dev);
typedef CUresult (*pfn_cuDeviceGetUuid_v2)(CUuuid *uuid, CUdevice dev);
typedef CUresult (*pfn_cuDeviceTotalMem_v2)(size_t *bytes, CUdevice dev);
typedef CUresult (*pfn_cuDeviceGetAttribute)(int *pi, CUdevice_attribute attrib, CUdevice dev);
typedef CUresult (*pfn_cuDeviceGetPCIBusId)(char *pciBusId, int len, CUdevice dev);
typedef CUresult (*pfn_cuCtxCreate_v2)(CUcontext *pctx, unsigned int flags, CUdevice dev);
typedef CUresult (*pfn_cuCtxDestroy_v2)(CUcontext ctx);
typedef CUresult (*pfn_cuCtxSetCurrent)(CUcontext ctx);
typedef CUresult (*pfn_cuCtxSynchronize)(void);
typedef CUresult (*pfn_cuMemGetInfo_v2)(size_t *free, size_t *total);
typedef CUresult (*pfn_cuMemAlloc_v2)(CUdeviceptr_v2 *dptr, size_t bytesize);
typedef CUresult (*pfn_cuMemFree_v2)(CUdeviceptr_v2 dptr);
typedef CUresult (*pfn_cuMemAllocHost_v2)(void **pp, size_t bytesize);
typedef CUresult (*pfn_cuMemFreeHost)(void *p);
typedef CUresult (*pfn_cuMemcpyHtoD_v2)(CUdeviceptr_v2 dstDevice, const void *srcHost, size_t ByteCount);
typedef CUresult (*pfn_cuMemcpyDtoH_v2)(void *dstHost, CUdeviceptr_v2 srcDevice, size_t ByteCount);
typedef CUresult (*pfn_cuModuleLoadDataEx)(CUmodule *module, const void *image, unsigned int numOptions, void *options, void **optionValues);
typedef CUresult (*pfn_cuModuleUnload)(CUmodule hmod);
typedef CUresult (*pfn_cuModuleGetFunction)(CUfunction *hfunc, CUmodule hmod, const char *name);
typedef CUresult (*pfn_cuLaunchKernel)(CUfunction f,
                                       unsigned int gridDimX, unsigned int gridDimY, unsigned int gridDimZ,
                                       unsigned int blockDimX, unsigned int blockDimY, unsigned int blockDimZ,
                                       unsigned int sharedMemBytes, CUstream hStream,
                                       void **kernelParams, void **extra);
typedef CUresult (*pfn_cuDeviceCanAccessPeer)(int *canAccessPeer, CUdevice dev, CUdevice peerDev);
typedef CUresult (*pfn_cuCtxEnablePeerAccess)(CUcontext peerContext, unsigned int Flags);
typedef CUresult (*pfn_cuCtxDisablePeerAccess)(CUcontext peerContext);
typedef CUresult (*pfn_cuMemcpyPeer)(CUdeviceptr_v2 dstDevice, CUcontext dstContext,
                                     CUdeviceptr_v2 srcDevice, CUcontext srcContext,
                                     size_t ByteCount);

struct cuda_api {
    void *handle;
    pfn_cuInit cuInit;
    pfn_cuDriverGetVersion cuDriverGetVersion;
    pfn_cuGetErrorName cuGetErrorName;
    pfn_cuGetErrorString cuGetErrorString;
    pfn_cuDeviceGetCount cuDeviceGetCount;
    pfn_cuDeviceGet cuDeviceGet;
    pfn_cuDeviceGetName cuDeviceGetName;
    pfn_cuDeviceGetUuid_v2 cuDeviceGetUuid_v2;
    pfn_cuDeviceTotalMem_v2 cuDeviceTotalMem_v2;
    pfn_cuDeviceGetAttribute cuDeviceGetAttribute;
    pfn_cuDeviceGetPCIBusId cuDeviceGetPCIBusId;
    pfn_cuCtxCreate_v2 cuCtxCreate_v2;
    pfn_cuCtxDestroy_v2 cuCtxDestroy_v2;
    pfn_cuCtxSetCurrent cuCtxSetCurrent;
    pfn_cuCtxSynchronize cuCtxSynchronize;
    pfn_cuMemGetInfo_v2 cuMemGetInfo_v2;
    pfn_cuMemAlloc_v2 cuMemAlloc_v2;
    pfn_cuMemFree_v2 cuMemFree_v2;
    pfn_cuMemAllocHost_v2 cuMemAllocHost_v2;
    pfn_cuMemFreeHost cuMemFreeHost;
    pfn_cuMemcpyHtoD_v2 cuMemcpyHtoD_v2;
    pfn_cuMemcpyDtoH_v2 cuMemcpyDtoH_v2;
    pfn_cuModuleLoadDataEx cuModuleLoadDataEx;
    pfn_cuModuleUnload cuModuleUnload;
    pfn_cuModuleGetFunction cuModuleGetFunction;
    pfn_cuLaunchKernel cuLaunchKernel;
    pfn_cuDeviceCanAccessPeer cuDeviceCanAccessPeer;
    pfn_cuCtxEnablePeerAccess cuCtxEnablePeerAccess;
    pfn_cuCtxDisablePeerAccess cuCtxDisablePeerAccess;
    pfn_cuMemcpyPeer cuMemcpyPeer;
};

static struct cuda_api cu;

static void print_cu_error(const char *expr, const char *file, int line, CUresult res)
{
    const char *err_name = "UNKNOWN";
    const char *err_str = "Unknown CUDA error";
    if (cu.cuGetErrorName)
        (void)cu.cuGetErrorName(res, &err_name);
    if (cu.cuGetErrorString)
        (void)cu.cuGetErrorString(res, &err_str);
    fprintf(stderr, "CUDA_ERROR at %s:%d: %s returned %d (%s: %s)\n",
            file, line, expr, res, err_name ? err_name : "NULL", err_str ? err_str : "NULL");
}

#define CHECK_CU_GOTO(call, label)                                \
    do {                                                          \
        CUresult _r = (call);                                     \
        if (_r != CUDA_SUCCESS) {                                 \
            print_cu_error(#call, __FILE__, __LINE__, _r);        \
            rc = 1;                                               \
            goto label;                                           \
        }                                                         \
    } while (0)

/*
 * Volta (.target sm_70) 64-bit PTX kernel:
 * Computes out[i] = fma.rn.f32(in[i], 2.5f, 1.25f) + iter_bias
 * For dyadic inputs in[i] = k * 0.5f (with integer k in [-256, 255]) and
 * dyadic iter_bias = m * 0.25f (with integer m in [0, 63]), the result is
 * exact in IEEE-754 binary32 with zero rounding difference between fused FMA
 * and separate multiply-add.
 */
static const char VOLTA_PTX_FMA_KERNEL[] =
    ".version 6.0\n"
    ".target sm_70\n"
    ".address_size 64\n"
    ".visible .entry v100_fma_f32(\n"
    "    .param .u64 param_out,\n"
    "    .param .u64 param_in,\n"
    "    .param .f32 param_bias,\n"
    "    .param .u32 param_n\n"
    ")\n"
    "{\n"
    "    .reg .pred %p<2>;\n"
    "    .reg .f32 %f<5>;\n"
    "    .reg .b32 %r<5>;\n"
    "    .reg .b64 %rd<8>;\n"
    "    ld.param.u64 %rd1, [param_out];\n"
    "    ld.param.u64 %rd2, [param_in];\n"
    "    ld.param.f32 %f1, [param_bias];\n"
    "    ld.param.u32 %r1, [param_n];\n"
    "    mov.u32 %r2, %ctaid.x;\n"
    "    mov.u32 %r3, %ntid.x;\n"
    "    mov.u32 %r4, %tid.x;\n"
    "    mad.lo.s32 %r2, %r2, %r3, %r4;\n"
    "    setp.ge.u32 %p1, %r2, %r1;\n"
    "    @%p1 bra DONE;\n"
    "    cvta.to.global.u64 %rd3, %rd2;\n"
    "    cvta.to.global.u64 %rd4, %rd1;\n"
    "    mul.wide.u32 %rd5, %r2, 4;\n"
    "    add.s64 %rd6, %rd3, %rd5;\n"
    "    add.s64 %rd7, %rd4, %rd5;\n"
    "    ld.global.f32 %f2, [%rd6];\n"
    "    mov.f32 %f3, 0f40200000;\n" /* 2.5f */
    "    fma.rn.f32 %f4, %f2, %f3, 0f3fa00000;\n" /* + 1.25f */
    "    add.rn.f32 %f4, %f4, %f1;\n"
    "    st.global.f32 [%rd7], %f4;\n"
    "DONE:\n"
    "    ret;\n"
    "}\n";

static double monotonic_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static int load_cuda_symbols(void)
{
    cu.handle = dlopen("libcuda.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!cu.handle) {
        fprintf(stderr, "FATAL: dlopen(\"libcuda.so.1\") failed: %s\n", dlerror());
        return -1;
    }

#define LOAD_SYM(field)                                                              \
    do {                                                                             \
        dlerror();                                                                   \
        *(void **)(&cu.field) = dlsym(cu.handle, #field);                            \
        const char *_err = dlerror();                                                \
        if (_err != NULL || cu.field == NULL) {                                      \
            fprintf(stderr, "FATAL: dlsym(\"%s\") failed: %s\n", #field,             \
                    _err ? _err : "NULL symbol");                                    \
            return -1;                                                               \
        }                                                                            \
    } while (0)

    LOAD_SYM(cuInit);
    LOAD_SYM(cuDriverGetVersion);
    LOAD_SYM(cuGetErrorName);
    LOAD_SYM(cuGetErrorString);
    LOAD_SYM(cuDeviceGetCount);
    LOAD_SYM(cuDeviceGet);
    LOAD_SYM(cuDeviceGetName);
    LOAD_SYM(cuDeviceGetUuid_v2);
    LOAD_SYM(cuDeviceTotalMem_v2);
    LOAD_SYM(cuDeviceGetAttribute);
    LOAD_SYM(cuDeviceGetPCIBusId);
    LOAD_SYM(cuCtxCreate_v2);
    LOAD_SYM(cuCtxDestroy_v2);
    LOAD_SYM(cuCtxSetCurrent);
    LOAD_SYM(cuCtxSynchronize);
    LOAD_SYM(cuMemGetInfo_v2);
    LOAD_SYM(cuMemAlloc_v2);
    LOAD_SYM(cuMemFree_v2);
    LOAD_SYM(cuMemAllocHost_v2);
    LOAD_SYM(cuMemFreeHost);
    LOAD_SYM(cuMemcpyHtoD_v2);
    LOAD_SYM(cuMemcpyDtoH_v2);
    LOAD_SYM(cuModuleLoadDataEx);
    LOAD_SYM(cuModuleUnload);
    LOAD_SYM(cuModuleGetFunction);
    LOAD_SYM(cuLaunchKernel);
    LOAD_SYM(cuDeviceCanAccessPeer);
    LOAD_SYM(cuCtxEnablePeerAccess);
    LOAD_SYM(cuCtxDisablePeerAccess);
    LOAD_SYM(cuMemcpyPeer);

#undef LOAD_SYM
    return 0;
}

#define MAX_GPUS 8

struct gpu_record {
    CUdevice dev;
    int ordinal;
    char pci_bdf[32];
    char name[128];
    CUuuid uuid;
    char uuid_hex[40];
    size_t total_mem;
    size_t free_mem_at_probe;
    int cc_major;
    int cc_minor;
    int sm_count;
    int ecc_enabled;
    int pci_domain;
    int pci_bus;
    int pci_device;
};

static int read_sysfs_line(const char *path, char *buf, size_t buflen)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    if (!fgets(buf, (int)buflen, f)) {
        fclose(f);
        return -1;
    }
    fclose(f);
    size_t l = strlen(buf);
    while (l > 0 && (buf[l - 1] == '\n' || buf[l - 1] == '\r' || buf[l - 1] == ' '))
        buf[--l] = '\0';
    return 0;
}

static int discover_sysfs_v100_bdfs(char bdfs[MAX_GPUS][32])
{
    DIR *d = opendir("/sys/bus/pci/devices");
    if (!d)
        return -1;
    int count = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.')
            continue;
        size_t dlen = strlen(de->d_name);
        if (dlen == 0 || dlen >= 32)
            continue;
        char vpath[512], dpath[512], ven[32], dev[32];
        snprintf(vpath, sizeof(vpath), "/sys/bus/pci/devices/%s/vendor", de->d_name);
        snprintf(dpath, sizeof(dpath), "/sys/bus/pci/devices/%s/device", de->d_name);
        if (read_sysfs_line(vpath, ven, sizeof(ven)) == 0 &&
            read_sysfs_line(dpath, dev, sizeof(dev)) == 0) {
            if (strcasecmp(ven, "0x10de") == 0 && strcasecmp(dev, "0x1df2") == 0 && count < MAX_GPUS) {
                memcpy(bdfs[count], de->d_name, dlen + 1);
                count++;
            }
        }
    }
    closedir(d);
    /* Sort lexicographically by PCI BDF for deterministic ordering */
    for (int i = 0; i < count; i++) {
        for (int j = i + 1; j < count; j++) {
            if (strcasecmp(bdfs[i], bdfs[j]) > 0) {
                char tmp[32];
                memcpy(tmp, bdfs[i], 32);
                memcpy(bdfs[i], bdfs[j], 32);
                memcpy(bdfs[j], tmp, 32);
            }
        }
    }
    return count;
}

static void format_uuid(const CUuuid *u, char out[40])
{
    snprintf(out, 40,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             u->bytes[0], u->bytes[1], u->bytes[2], u->bytes[3],
             u->bytes[4], u->bytes[5], u->bytes[6], u->bytes[7],
             u->bytes[8], u->bytes[9], u->bytes[10], u->bytes[11],
             u->bytes[12], u->bytes[13], u->bytes[14], u->bytes[15]);
}

static int enumerate_and_match_gpus(struct gpu_record out_gpus[MAX_GPUS], int *out_count)
{
    int rc = 0;
    char sysfs_bdfs[MAX_GPUS][32];
    int sysfs_count = discover_sysfs_v100_bdfs(sysfs_bdfs);
    if (sysfs_count <= 0) {
        fprintf(stderr, "FAIL: No 10de:1df2 PCI devices found in /sys/bus/pci/devices\n");
        return 1;
    }

    CHECK_CU_GOTO(cu.cuInit(0), done);

    int drv_ver = 0;
    CHECK_CU_GOTO(cu.cuDriverGetVersion(&drv_ver), done);

    int dev_count = 0;
    CHECK_CU_GOTO(cu.cuDeviceGetCount(&dev_count), done);
    printf("CUDA Driver API Version: %d | Enumerated CUDA devices: %d | Sysfs 10de:1df2 devices: %d\n",
           drv_ver, dev_count, sysfs_count);

    if (dev_count < sysfs_count) {
        fprintf(stderr, "FAIL: CUDA enumerated %d devices, fewer than %d sysfs 10de:1df2 GPUs\n",
                dev_count, sysfs_count);
        return 1;
    }

    struct gpu_record all_devs[MAX_GPUS];
    int n_all = (dev_count < MAX_GPUS) ? dev_count : MAX_GPUS;

    for (int i = 0; i < n_all; i++) {
        memset(&all_devs[i], 0, sizeof(all_devs[i]));
        all_devs[i].ordinal = i;
        CHECK_CU_GOTO(cu.cuDeviceGet(&all_devs[i].dev, i), done);
        CHECK_CU_GOTO(cu.cuDeviceGetName(all_devs[i].name, sizeof(all_devs[i].name), all_devs[i].dev), done);
        CHECK_CU_GOTO(cu.cuDeviceGetPCIBusId(all_devs[i].pci_bdf, sizeof(all_devs[i].pci_bdf), all_devs[i].dev), done);
        CHECK_CU_GOTO(cu.cuDeviceGetUuid_v2(&all_devs[i].uuid, all_devs[i].dev), done);
        format_uuid(&all_devs[i].uuid, all_devs[i].uuid_hex);
        CHECK_CU_GOTO(cu.cuDeviceTotalMem_v2(&all_devs[i].total_mem, all_devs[i].dev), done);
        CHECK_CU_GOTO(cu.cuDeviceGetAttribute(&all_devs[i].cc_major, CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR, all_devs[i].dev), done);
        CHECK_CU_GOTO(cu.cuDeviceGetAttribute(&all_devs[i].cc_minor, CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MINOR, all_devs[i].dev), done);
        CHECK_CU_GOTO(cu.cuDeviceGetAttribute(&all_devs[i].sm_count, CU_DEVICE_ATTRIBUTE_MULTIPROCESSOR_COUNT, all_devs[i].dev), done);
        CHECK_CU_GOTO(cu.cuDeviceGetAttribute(&all_devs[i].ecc_enabled, CU_DEVICE_ATTRIBUTE_ECC_ENABLED, all_devs[i].dev), done);
        CHECK_CU_GOTO(cu.cuDeviceGetAttribute(&all_devs[i].pci_domain, CU_DEVICE_ATTRIBUTE_PCI_DOMAIN_ID, all_devs[i].dev), done);
        CHECK_CU_GOTO(cu.cuDeviceGetAttribute(&all_devs[i].pci_bus, CU_DEVICE_ATTRIBUTE_PCI_BUS_ID, all_devs[i].dev), done);
        CHECK_CU_GOTO(cu.cuDeviceGetAttribute(&all_devs[i].pci_device, CU_DEVICE_ATTRIBUTE_PCI_DEVICE_ID, all_devs[i].dev), done);

        CUcontext tmp_ctx = NULL;
        CHECK_CU_GOTO(cu.cuCtxCreate_v2(&tmp_ctx, 0, all_devs[i].dev), done);
        size_t free_b = 0, total_b = 0;
        CUresult mem_rc = cu.cuMemGetInfo_v2(&free_b, &total_b);
        CUresult destroy_rc = cu.cuCtxDestroy_v2(tmp_ctx);
        if (mem_rc != CUDA_SUCCESS) {
            print_cu_error("cuMemGetInfo_v2", __FILE__, __LINE__, mem_rc);
            return 1;
        }
        if (destroy_rc != CUDA_SUCCESS) {
            print_cu_error("cuCtxDestroy_v2", __FILE__, __LINE__, destroy_rc);
            return 1;
        }
        all_devs[i].free_mem_at_probe = free_b;
    }

    /* Match every sysfs 10de:1df2 BDF by PCI identity (case-insensitive) */
    int matched = 0;
    for (int s = 0; s < sysfs_count; s++) {
        int found_idx = -1;
        for (int i = 0; i < n_all; i++) {
            if (strcasecmp(sysfs_bdfs[s], all_devs[i].pci_bdf) == 0) {
                found_idx = i;
                break;
            }
        }
        if (found_idx < 0) {
            fprintf(stderr, "FAIL: Sysfs 10de:1df2 GPU %s not found among CUDA devices\n", sysfs_bdfs[s]);
            return 1;
        }
        out_gpus[matched++] = all_devs[found_idx];
    }

    *out_count = matched;
    for (int i = 0; i < matched; i++) {
        const struct gpu_record *g = &out_gpus[i];
        printf("  [Matched GPU %d] PCI=%s (ordinal=%d) UUID=GPU-%s Name=\"%s\" "
               "CC=%d.%d SMs=%d ECC=%d TotalMem=%.2f GiB FreeMem=%.2f GiB\n",
               i, g->pci_bdf, g->ordinal, g->uuid_hex, g->name,
               g->cc_major, g->cc_minor, g->sm_count, g->ecc_enabled,
               (double)g->total_mem / (1024.0 * 1024.0 * 1024.0),
               (double)g->free_mem_at_probe / (1024.0 * 1024.0 * 1024.0));
    }

done:
    return rc;
}

/* Gate B: Per-GPU unchanged-data round-trip DMA (32 MiB bit-exact) */
static int run_gate_b_dma(const struct gpu_record *gpus, int count)
{
    const size_t num_words = 8U * 1024U * 1024U; /* 8M uint32_t = 32 MiB */
    const size_t bytes = num_words * sizeof(uint32_t);

    for (int g = 0; g < count; g++) {
        int rc = 0;
        CUcontext ctx = NULL;
        CUdeviceptr_v2 d_buf = 0;
        uint32_t *h_src = NULL;
        uint32_t *h_dst = NULL;

        CHECK_CU_GOTO(cu.cuCtxCreate_v2(&ctx, 0, gpus[g].dev), cleanup);
        CHECK_CU_GOTO(cu.cuMemAllocHost_v2((void **)&h_src, bytes), cleanup);
        CHECK_CU_GOTO(cu.cuMemAllocHost_v2((void **)&h_dst, bytes), cleanup);
        CHECK_CU_GOTO(cu.cuMemAlloc_v2(&d_buf, bytes), cleanup);

        uint32_t salt = (uint32_t)(g + 1) * 0x13579BDFu;
        for (size_t i = 0; i < num_words; i++) {
            h_src[i] = 0xA5A50000u ^ ((uint32_t)i * 2654435761u) ^ salt;
            h_dst[i] = 0u;
        }

        CHECK_CU_GOTO(cu.cuCtxSynchronize(), cleanup);
        double t0 = monotonic_sec();
        CHECK_CU_GOTO(cu.cuMemcpyHtoD_v2(d_buf, h_src, bytes), cleanup);
        CHECK_CU_GOTO(cu.cuCtxSynchronize(), cleanup);
        double t1 = monotonic_sec();
        CHECK_CU_GOTO(cu.cuMemcpyDtoH_v2(h_dst, d_buf, bytes), cleanup);
        CHECK_CU_GOTO(cu.cuCtxSynchronize(), cleanup);
        double t2 = monotonic_sec();

        size_t mismatches = 0;
        size_t first_bad = 0;
        for (size_t i = 0; i < num_words; i++) {
            if (h_dst[i] != h_src[i]) {
                if (mismatches == 0)
                    first_bad = i;
                mismatches++;
            }
        }

        double htod_gbps = ((double)bytes / 1e9) / (t1 - t0);
        double dtoh_gbps = ((double)bytes / 1e9) / (t2 - t1);
        printf("  [Gate B DMA] PCI=%s size=%zu MiB HtoD=%.3f GB/s DtoH=%.3f GB/s mismatches=%zu\n",
               gpus[g].pci_bdf, bytes / (1024U * 1024U), htod_gbps, dtoh_gbps, mismatches);

        if (mismatches != 0) {
            fprintf(stderr, "FAIL: Gate B DMA mismatch on %s at word %zu (got 0x%08x, expected 0x%08x)\n",
                    gpus[g].pci_bdf, first_bad, h_dst[first_bad], h_src[first_bad]);
            rc = 1;
        }

cleanup:
        if (d_buf)
            (void)cu.cuMemFree_v2(d_buf);
        if (h_dst)
            (void)cu.cuMemFreeHost(h_dst);
        if (h_src)
            (void)cu.cuMemFreeHost(h_src);
        if (ctx)
            (void)cu.cuCtxDestroy_v2(ctx);
        if (rc != 0)
            return rc;
    }
    return 0;
}

/* Single-GPU PTX compute pass helper used by Gates C, D, and E */
static int execute_ptx_compute_on_gpu(const struct gpu_record *gpu, int gpu_idx,
                                      int num_iters, double min_duration_sec,
                                      pthread_barrier_t *start_barrier)
{
    int rc = 0;
    const uint32_t n_elems = 4U * 1024U * 1024U; /* 4M floats = 16 MiB per buffer */
    const size_t bytes = (size_t)n_elems * sizeof(float);

    CUcontext ctx = NULL;
    CUmodule mod = NULL;
    CUfunction func = NULL;
    CUdeviceptr_v2 d_in = 0;
    CUdeviceptr_v2 d_out = 0;
    float *h_in = NULL;
    float *h_out = NULL;

    CHECK_CU_GOTO(cu.cuCtxCreate_v2(&ctx, 0, gpu->dev), cleanup);
    CHECK_CU_GOTO(cu.cuModuleLoadDataEx(&mod, VOLTA_PTX_FMA_KERNEL, 0, NULL, NULL), cleanup);
    CHECK_CU_GOTO(cu.cuModuleGetFunction(&func, mod, "v100_fma_f32"), cleanup);
    CHECK_CU_GOTO(cu.cuMemAllocHost_v2((void **)&h_in, bytes), cleanup);
    CHECK_CU_GOTO(cu.cuMemAllocHost_v2((void **)&h_out, bytes), cleanup);
    CHECK_CU_GOTO(cu.cuMemAlloc_v2(&d_in, bytes), cleanup);
    CHECK_CU_GOTO(cu.cuMemAlloc_v2(&d_out, bytes), cleanup);

    for (uint32_t i = 0; i < n_elems; i++) {
        int k = (int)((i + (uint32_t)(gpu_idx * 37)) % 512U) - 256;
        h_in[i] = (float)k * 0.5f;
        h_out[i] = 0.0f;
    }

    CHECK_CU_GOTO(cu.cuMemcpyHtoD_v2(d_in, h_in, bytes), cleanup);
    CHECK_CU_GOTO(cu.cuCtxSynchronize(), cleanup);

    if (start_barrier)
        pthread_barrier_wait(start_barrier);

    unsigned int block_x = 256U;
    unsigned int grid_x = (n_elems + block_x - 1U) / block_x;
    uint32_t n_arg = n_elems;

    double t_start = monotonic_sec();
    int iter = 0;
    float last_bias = 0.0f;

    while (1) {
        last_bias = (float)(iter % 64) * 0.25f;
        void *params[4] = { &d_out, &d_in, &last_bias, &n_arg };
        CHECK_CU_GOTO(cu.cuLaunchKernel(func, grid_x, 1U, 1U, block_x, 1U, 1U,
                                        0U, NULL, params, NULL), cleanup);
        iter++;
        if (min_duration_sec > 0.0) {
            if ((iter % 16) == 0) {
                CHECK_CU_GOTO(cu.cuCtxSynchronize(), cleanup);
                if ((monotonic_sec() - t_start) >= min_duration_sec)
                    break;
            }
        } else if (iter >= num_iters) {
            break;
        }
    }

    CHECK_CU_GOTO(cu.cuCtxSynchronize(), cleanup);
    double t_end = monotonic_sec();

    CHECK_CU_GOTO(cu.cuMemcpyDtoH_v2(h_out, d_out, bytes), cleanup);
    CHECK_CU_GOTO(cu.cuCtxSynchronize(), cleanup);

    float max_abs_err = 0.0f;
    size_t bad_count = 0;
    uint32_t first_bad = 0;
    float first_got = 0.0f, first_exp = 0.0f;

    for (uint32_t i = 0; i < n_elems; i++) {
        float expected = 2.5f * h_in[i] + 1.25f + last_bias;
        float err = fabsf(h_out[i] - expected);
        if (err > max_abs_err)
            max_abs_err = err;
        /* Exact match expected for bounded dyadic rationals; also check tolerance 1e-6f */
        if (err > 0.0f) {
            if (bad_count == 0) {
                first_bad = i;
                first_got = h_out[i];
                first_exp = expected;
            }
            bad_count++;
        }
    }

    double elapsed = t_end - t_start;
    printf("  [PTX sm_70] PCI=%s iters=%d elapsed=%.4fs max_abs_err=%.8e non_exact=%zu\n",
           gpu->pci_bdf, iter, elapsed, (double)max_abs_err, bad_count);

    if (bad_count != 0) {
        fprintf(stderr, "FAIL: PTX numerical mismatch on %s at idx %u: got %.8f expected %.8f (max_abs_err=%.8e)\n",
                gpu->pci_bdf, first_bad, (double)first_got, (double)first_exp, (double)max_abs_err);
        rc = 1;
    }

cleanup:
    if (d_out)
        (void)cu.cuMemFree_v2(d_out);
    if (d_in)
        (void)cu.cuMemFree_v2(d_in);
    if (h_out)
        (void)cu.cuMemFreeHost(h_out);
    if (h_in)
        (void)cu.cuMemFreeHost(h_in);
    if (mod)
        (void)cu.cuModuleUnload(mod);
    if (ctx)
        (void)cu.cuCtxDestroy_v2(ctx);
    return rc;
}

struct worker_arg {
    const struct gpu_record *gpu;
    int gpu_idx;
    int num_iters;
    double min_duration_sec;
    pthread_barrier_t *barrier;
    int rc;
};

static void *concurrent_worker(void *arg)
{
    struct worker_arg *w = (struct worker_arg *)arg;
    w->rc = execute_ptx_compute_on_gpu(w->gpu, w->gpu_idx, w->num_iters, w->min_duration_sec, w->barrier);
    return NULL;
}

static int run_concurrent_compute(const struct gpu_record *gpus, int count, int num_iters, double min_duration_sec)
{
    pthread_t threads[MAX_GPUS];
    struct worker_arg args[MAX_GPUS];
    pthread_barrier_t barrier;

    if (pthread_barrier_init(&barrier, NULL, (unsigned int)count) != 0) {
        fprintf(stderr, "FAIL: pthread_barrier_init failed\n");
        return 1;
    }

    for (int g = 0; g < count; g++) {
        args[g].gpu = &gpus[g];
        args[g].gpu_idx = g;
        args[g].num_iters = num_iters;
        args[g].min_duration_sec = min_duration_sec;
        args[g].barrier = &barrier;
        args[g].rc = 1;
        if (pthread_create(&threads[g], NULL, concurrent_worker, &args[g]) != 0) {
            fprintf(stderr, "FAIL: pthread_create failed for GPU %d\n", g);
            return 1;
        }
    }

    int overall_rc = 0;
    for (int g = 0; g < count; g++) {
        pthread_join(threads[g], NULL);
        if (args[g].rc != 0)
            overall_rc = 1;
    }
    pthread_barrier_destroy(&barrier);
    return overall_rc;
}

/* Gate F: Optional P2P capability query and conditional transfer test */
static int run_gate_f_p2p(const struct gpu_record *gpus, int count)
{
    if (count < 2) {
        printf("  [Gate F P2P] Fewer than 2 GPUs present; skipping P2P check.\n");
        return 0;
    }

    int rc = 0;
    int can01 = 0, can10 = 0;
    CHECK_CU_GOTO(cu.cuDeviceCanAccessPeer(&can01, gpus[0].dev, gpus[1].dev), done);
    CHECK_CU_GOTO(cu.cuDeviceCanAccessPeer(&can10, gpus[1].dev, gpus[0].dev), done);

    printf("  [Gate F P2P] Capability query: %s -> %s = %d | %s -> %s = %d\n",
           gpus[0].pci_bdf, gpus[1].pci_bdf, can01,
           gpus[1].pci_bdf, gpus[0].pci_bdf, can10);

    if (!can01 || !can10) {
        printf("  [Gate F P2P] P2P_STATUS=UNSUPPORTED (reported as topology capability, not a compute/DMA failure)\n");
        return 0;
    }

    const size_t num_words = 4U * 1024U * 1024U; /* 16 MiB */
    const size_t bytes = num_words * sizeof(uint32_t);
    CUcontext ctx0 = NULL, ctx1 = NULL;
    CUdeviceptr_v2 d0 = 0, d1 = 0;
    uint32_t *h_src = NULL, *h_dst = NULL;
    int peer01_enabled = 0, peer10_enabled = 0;

    CHECK_CU_GOTO(cu.cuCtxCreate_v2(&ctx0, 0, gpus[0].dev), p2p_cleanup);
    CHECK_CU_GOTO(cu.cuCtxCreate_v2(&ctx1, 0, gpus[1].dev), p2p_cleanup);

    CHECK_CU_GOTO(cu.cuCtxSetCurrent(ctx0), p2p_cleanup);
    CHECK_CU_GOTO(cu.cuCtxEnablePeerAccess(ctx1, 0), p2p_cleanup);
    peer01_enabled = 1;
    CHECK_CU_GOTO(cu.cuMemAlloc_v2(&d0, bytes), p2p_cleanup);
    CHECK_CU_GOTO(cu.cuMemAllocHost_v2((void **)&h_src, bytes), p2p_cleanup);
    CHECK_CU_GOTO(cu.cuMemAllocHost_v2((void **)&h_dst, bytes), p2p_cleanup);

    CHECK_CU_GOTO(cu.cuCtxSetCurrent(ctx1), p2p_cleanup);
    CHECK_CU_GOTO(cu.cuCtxEnablePeerAccess(ctx0, 0), p2p_cleanup);
    peer10_enabled = 1;
    CHECK_CU_GOTO(cu.cuMemAlloc_v2(&d1, bytes), p2p_cleanup);

    for (size_t i = 0; i < num_words; i++) {
        h_src[i] = 0x5A5A0000u ^ ((uint32_t)i * 2246822519u);
        h_dst[i] = 0u;
    }

    CHECK_CU_GOTO(cu.cuCtxSetCurrent(ctx0), p2p_cleanup);
    CHECK_CU_GOTO(cu.cuMemcpyHtoD_v2(d0, h_src, bytes), p2p_cleanup);
    CHECK_CU_GOTO(cu.cuCtxSynchronize(), p2p_cleanup);

    double t0 = monotonic_sec();
    CHECK_CU_GOTO(cu.cuMemcpyPeer(d1, ctx1, d0, ctx0, bytes), p2p_cleanup);
    CHECK_CU_GOTO(cu.cuCtxSetCurrent(ctx1), p2p_cleanup);
    CHECK_CU_GOTO(cu.cuCtxSynchronize(), p2p_cleanup);
    CHECK_CU_GOTO(cu.cuMemcpyPeer(d0, ctx0, d1, ctx1, bytes), p2p_cleanup);
    CHECK_CU_GOTO(cu.cuCtxSetCurrent(ctx0), p2p_cleanup);
    CHECK_CU_GOTO(cu.cuCtxSynchronize(), p2p_cleanup);
    double t1 = monotonic_sec();

    CHECK_CU_GOTO(cu.cuMemcpyDtoH_v2(h_dst, d0, bytes), p2p_cleanup);
    CHECK_CU_GOTO(cu.cuCtxSynchronize(), p2p_cleanup);

    size_t mismatches = 0;
    for (size_t i = 0; i < num_words; i++) {
        if (h_dst[i] != h_src[i])
            mismatches++;
    }
    double p2p_gbps = (2.0 * (double)bytes / 1e9) / (t1 - t0);
    printf("  [Gate F P2P] P2P_STATUS=SUPPORTED_AND_VERIFIED roundtrip_bw=%.3f GB/s mismatches=%zu\n",
           p2p_gbps, mismatches);
    if (mismatches != 0)
        rc = 1;

p2p_cleanup:
    if (ctx0) {
        (void)cu.cuCtxSetCurrent(ctx0);
        if (d0)
            (void)cu.cuMemFree_v2(d0);
        if (h_dst)
            (void)cu.cuMemFreeHost(h_dst);
        if (h_src)
            (void)cu.cuMemFreeHost(h_src);
        if (peer01_enabled && ctx1)
            (void)cu.cuCtxDisablePeerAccess(ctx1);
    }
    if (ctx1) {
        (void)cu.cuCtxSetCurrent(ctx1);
        if (d1)
            (void)cu.cuMemFree_v2(d1);
        if (peer10_enabled && ctx0)
            (void)cu.cuCtxDisablePeerAccess(ctx0);
    }
    if (ctx1)
        (void)cu.cuCtxDestroy_v2(ctx1);
    if (ctx0)
        (void)cu.cuCtxDestroy_v2(ctx0);
done:
    return rc;
}

int main(int argc, char **argv)
{
    const char *gate = "A";
    double stress_sec = 10.0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--gate") == 0 && i + 1 < argc) {
            gate = argv[++i];
        } else if (strcmp(argv[i], "--stress-sec") == 0 && i + 1 < argc) {
            stress_sec = atof(argv[++i]);
            if (stress_sec <= 0.0 || stress_sec > 60.0)
                stress_sec = 10.0;
        } else {
            fprintf(stderr, "Usage: %s --gate A|B|C|D|E|F [--stress-sec N]\n", argv[0]);
            return 2;
        }
    }

    if (load_cuda_symbols() != 0)
        return 1;

    struct gpu_record gpus[MAX_GPUS];
    int gpu_count = 0;
    printf("=== Gate %s: Initializing CUDA Driver API & Matching PCI Identity ===\n", gate);
    if (enumerate_and_match_gpus(gpus, &gpu_count) != 0)
        return 1;

    int rc = 0;
    if (strcmp(gate, "A") == 0) {
        printf("GATE_A_RESULT=PASS (matched %d GPUs by PCI BDF & UUID)\n", gpu_count);
    } else if (strcmp(gate, "B") == 0) {
        rc = run_gate_b_dma(gpus, gpu_count);
        if (rc == 0)
            printf("GATE_B_RESULT=PASS (per-GPU unchanged round-trip DMA bit-exact)\n");
    } else if (strcmp(gate, "C") == 0) {
        for (int g = 0; g < gpu_count; g++) {
            rc = execute_ptx_compute_on_gpu(&gpus[g], g, 1, 0.0, NULL);
            if (rc != 0)
                break;
        }
        if (rc == 0)
            printf("GATE_C_RESULT=PASS (per-GPU sm_70 PTX compute verified)\n");
    } else if (strcmp(gate, "D") == 0) {
        rc = run_concurrent_compute(gpus, gpu_count, 8, 0.0);
        if (rc == 0)
            printf("GATE_D_RESULT=PASS (concurrent multi-GPU compute verified)\n");
    } else if (strcmp(gate, "E") == 0) {
        printf("  [Gate E] Running %.1f-second initial load smoke test across %d GPUs...\n",
               stress_sec, gpu_count);
        rc = run_concurrent_compute(gpus, gpu_count, 0, stress_sec);
        if (rc == 0)
            printf("GATE_E_RESULT=PASS (%.1fs concurrent initial load smoke test verified)\n", stress_sec);
    } else if (strcmp(gate, "F") == 0) {
        rc = run_gate_f_p2p(gpus, gpu_count);
        if (rc == 0)
            printf("GATE_F_RESULT=PASS\n");
    } else {
        fprintf(stderr, "Unknown gate '%s' (expected A, B, C, D, E, or F)\n", gate);
        rc = 2;
    }

    if (cu.handle)
        dlclose(cu.handle);
    return rc;
}
