#include <linux/init.h>
#include <linux/module.h>
#include <linux/gcma.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/errno.h>
#include <linux/of.h>
#include <linux/atomic.h>
#include <linux/ktime.h>
#include <linux/time64.h>

// 模块参数（可自定义GCMA区域和分配大小）
static unsigned long gcma_phys = 0x70000000;  // GCMA区域起始物理地址
module_param(gcma_phys, ulong, 0644);
MODULE_PARM_DESC(gcma_phys, "GCMA region start physical address (page-aligned)");

static int gcma_size_mb = 4096;  // GCMA区域总大小（4GB）
module_param(gcma_size_mb, int, 0644);
MODULE_PARM_DESC(gcma_size_mb, "GCMA region total size (MB, page-aligned, max 4096 for 4GB)");

static int alloc_size_mb = 4096;  // 测试分配大小（4GB，与GCMA区域等大）
module_param(alloc_size_mb, int, 0644);
MODULE_PARM_DESC(alloc_size_mb, "Test allocate size (MB, page-aligned, <= GCMA size)");

// 全局变量
static unsigned long gcma_start_pfn;  // GCMA区域起始PFN
static unsigned long gcma_end_pfn;    // GCMA区域结束PFN
static unsigned long alloc_start_pfn; // 测试分配起始PFN
static unsigned long alloc_end_pfn;   // 测试分配结束PFN
static size_t gcma_size;              // GCMA区域大小（字节）
static size_t alloc_size;             // 测试分配大小（字节）
static bool gcma_registered = false;  // GCMA区域注册状态（避免重复注册）
static bool allocated = false;        // 内存分配状态
static atomic_t module_ref = ATOMIC_INIT(0);  // 模块引用计数（防止多实例冲突）

// 辅助函数：将微秒转为"X ms Y us"格式（无浮点运算）
static void us_to_ms_us(s64 us, u32 *ms, u32 *us_remain)
{
    *ms = (u32)(us / 1000);          // 整数除法取毫秒部分
    *us_remain = (u32)(us % 1000);   // 取余得剩余微秒部分
}

// 模块加载：注册GCMA区域 → 计时分配内存
static int __init gcma_test_init(void)
{
    phys_addr_t gcma_phys_addr = gcma_phys;
    phys_addr_t gcma_phys_end;
    phys_addr_t alloc_phys_start;
    phys_addr_t alloc_phys_end;
    ktime_t start_time, end_time;
    s64 alloc_cost_us;
    u32 alloc_ms, alloc_us_remain;  // 毫秒+剩余微秒
    int ret;

    // 防止模块被重复加载
    if (atomic_xchg(&module_ref, 1) != 0) {
        pr_err("GCMA Test: Module already loaded! Only one instance allowed.\n");
        return -EBUSY;
    }

    pr_info("GCMA Test: Init start (GCMA: 0x%pa, size: %d MB, alloc: %d MB)\n",
            &gcma_phys_addr, gcma_size_mb, alloc_size_mb);

    // 1. 大内存场景额外校验
    if (gcma_size_mb > 8192) {
        pr_err("GCMA Test: GCMA size %d MB too large! Max 4096 MB (4GB)\n", gcma_size_mb);
        ret = -EINVAL;
        goto err_module_ref;
    }

    if (alloc_size_mb > gcma_size_mb) {
        pr_err("GCMA Test: Alloc size %d MB exceeds GCMA size %d MB\n",
               alloc_size_mb, gcma_size_mb);
        ret = -EINVAL;
        goto err_module_ref;
    }

    // 2. 页对齐校验
    if (gcma_phys_addr & (PAGE_SIZE - 1)) {
        pr_err("GCMA Test: GCMA phys_addr 0x%pa not page-aligned (PAGE_SIZE=%lu)\n",
               &gcma_phys_addr, PAGE_SIZE);
        ret = -EINVAL;
        goto err_module_ref;
    }

    gcma_size = (size_t)gcma_size_mb * 1024 * 1024;
    if (gcma_size & (PAGE_SIZE - 1)) {
        pr_err("GCMA Test: GCMA size %d MB not page-aligned\n", gcma_size_mb);
        ret = -EINVAL;
        goto err_module_ref;
    }

    // 3. 地址溢出校验
    if (gcma_phys_addr + gcma_size < gcma_phys_addr) {
        pr_err("GCMA Test: GCMA region address overflow (0x%pa + %d MB)\n",
               &gcma_phys_addr, gcma_size_mb);
        ret = -EINVAL;
        goto err_module_ref;
    }
    gcma_phys_end = gcma_phys_addr + gcma_size - 1;
    pr_info("GCMA Test: Trying to register GCMA region 0x%pa-0x%pa\n",
            &gcma_phys_addr, &gcma_phys_end);

    // 4. 注册GCMA区域
    ret = register_gcma_area("gcma_test", gcma_phys_addr, gcma_size);
    if (ret) {
        pr_err("GCMA Test: Failed to register GCMA area (ret=%d) → 物理地址已占用/超出系统内存！\n", ret);
        goto err_module_ref;
    }
    gcma_registered = true;
    gcma_start_pfn = gcma_phys_addr >> PAGE_SHIFT;
    gcma_end_pfn = gcma_start_pfn + (gcma_size >> PAGE_SHIFT) - 1;
    pr_info("GCMA Test: Registered GCMA area successfully (PFN: %lu-%lu, total pages: %lu)\n",
            gcma_start_pfn, gcma_end_pfn, gcma_end_pfn - gcma_start_pfn + 1);

    // 5. 分配参数计算
    alloc_size = (size_t)alloc_size_mb * 1024 * 1024;
    if (alloc_size & (PAGE_SIZE - 1)) {
        pr_err("GCMA Test: Alloc size %d MB not page-aligned\n", alloc_size_mb);
        ret = -EINVAL;
        goto err_unregister;
    }

    alloc_start_pfn = gcma_start_pfn;
    alloc_end_pfn = alloc_start_pfn + (alloc_size >> PAGE_SHIFT) - 1;
    if (alloc_end_pfn > gcma_end_pfn) {
        pr_err("GCMA Test: Alloc PFN range %lu-%lu out of GCMA area\n",
               alloc_start_pfn, alloc_end_pfn);
        ret = -EINVAL;
        goto err_unregister;
    }

    alloc_phys_start = (phys_addr_t)alloc_start_pfn << PAGE_SHIFT;
    alloc_phys_end = (phys_addr_t)alloc_end_pfn << PAGE_SHIFT;

    // 6. 计时分配GCMA内存（无浮点运算）
    pr_info("GCMA Test: Starting to allocate %d MB memory...\n", alloc_size_mb);
    start_time = ktime_get();
    gcma_alloc_range(alloc_start_pfn, alloc_end_pfn);
    end_time = ktime_get();
    alloc_cost_us = ktime_to_us(ktime_sub(end_time, start_time));
    us_to_ms_us(alloc_cost_us, &alloc_ms, &alloc_us_remain);  // 整数转换

    allocated = true;
    // 用"毫秒.微秒"格式显示（例如 123 ms 456 us → 123.456 ms）
    pr_info("GCMA Test: Allocate success! "
            "PFN: %lu-%lu, Phys: 0x%pa-0x%pa, "
            "Cost: %u ms %u us (%.3u.%.3u ms)\n",
            alloc_start_pfn, alloc_end_pfn,
            &alloc_phys_start, &alloc_phys_end,
            alloc_ms, alloc_us_remain,
            alloc_ms, alloc_us_remain);  // 整数拼接，模拟3位小数

    return 0;

// 错误处理流程
err_unregister:
    pr_warn("GCMA Test: Init failed, GCMA area remains registered (system reboot to clean)\n");
    gcma_registered = false;
err_module_ref:
    atomic_set(&module_ref, 0);
    return ret;
}

// 模块卸载：计时释放内存
static void __exit gcma_test_exit(void)
{
    ktime_t start_time, end_time;
    s64 free_cost_us;
    u32 free_ms, free_us_remain;  // 毫秒+剩余微秒

    pr_info("GCMA Test: Exit start\n");

    // 计时释放内存（无浮点运算）
    if (allocated) {
        pr_info("GCMA Test: Starting to free %d MB memory...\n", alloc_size_mb);
        start_time = ktime_get();
        gcma_free_range(alloc_start_pfn, alloc_end_pfn);
        end_time = ktime_get();
        free_cost_us = ktime_to_us(ktime_sub(end_time, start_time));
        us_to_ms_us(free_cost_us, &free_ms, &free_us_remain);  // 整数转换

        pr_info("GCMA Test: Free success! Cost: %u ms %u us (%.3u.%.3u ms)\n",
               free_ms, free_us_remain,
               free_ms, free_us_remain);  // 整数拼接显示
        allocated = false;
    }

    // 重置模块引用计数
    atomic_set(&module_ref, 0);
    pr_info("GCMA Test: Exit complete\n");
}

module_init(gcma_test_init);
module_exit(gcma_test_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("GCMA Test Module (With Alloc/Free Time Measurement, No Floating Point)");
MODULE_AUTHOR("Jinlong Wang");