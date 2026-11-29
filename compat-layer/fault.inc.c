/* GPU fault report, MALI_COMPAT_FAULT_REPORT=1 (included by bc_emu.inc.c). */

/* ---- GPU fault report (MALI_COMPAT_FAULT_REPORT=1) ---- */
static VKAPI_ATTR VkDeviceAddress VKAPI_CALL compat_vkGetBufferDeviceAddress(VkDevice device, const VkBufferDeviceAddressInfo *info)
{
    DeviceEntry *de = get_device_entry(device);
    VkDeviceAddress va = de->next_GetBufferDeviceAddress(device, info);
    pthread_mutex_lock(&g_bc_lock);
    BufInfo *b = (BufInfo *)u64map_get(&g_bufs, HKEY(info->buffer));
    if (b) b->va = va;
    pthread_mutex_unlock(&g_bc_lock);
    return va;
}

static void fault_report(DeviceEntry *de)
{
    if (!de || !de->fault_enabled || de->fault_reported)
        return;
    de->fault_reported = 1;
    FILE *f = fopen("/tmp/mali-compat-fault.log", "a");
    if (!f) f = stderr;
    time_t now = time(NULL); struct tm tmv; localtime_r(&now, &tmv);
    fprintf(f, "=== %02d:%02d:%02d DEVICE_LOST: libmali VK_EXT_device_fault report ===\n", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    VkDeviceFaultCountsEXT counts = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    VkResult r = VK_INCOMPLETE;
    for (int tries = 0; tries < 20; tries++) {          /* info may lag the device-lost a little */
        counts.addressInfoCount = counts.vendorInfoCount = 0; counts.vendorBinarySize = 0;
        r = de->next_GetDeviceFaultInfoEXT(de->device, &counts, NULL);
        if (r == VK_SUCCESS && (counts.addressInfoCount || counts.vendorInfoCount)) break;
        struct timespec ts = {0, 50000000}; nanosleep(&ts, NULL);
    }
    fprintf(f, "counts: result=%d addresses=%u vendor=%u binary=%llu\n", (int)r, counts.addressInfoCount,
            counts.vendorInfoCount, (unsigned long long)counts.vendorBinarySize);
    VkDeviceFaultAddressInfoEXT addr[32]; VkDeviceFaultVendorInfoEXT vend[32];
    if (counts.addressInfoCount > 32) counts.addressInfoCount = 32;
    if (counts.vendorInfoCount > 32) counts.vendorInfoCount = 32;
    counts.vendorBinarySize = 0;
    VkDeviceFaultInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT, .pAddressInfos = addr, .pVendorInfos = vend};
    r = de->next_GetDeviceFaultInfoEXT(de->device, &counts, &info);
    static const char *tn[] = {"NONE","READ_INVALID","WRITE_INVALID","EXECUTE_INVALID","IP_UNKNOWN","IP_INVALID","IP_FAULT"};
    fprintf(f, "info: result=%d description=\"%s\"\n", (int)r, info.description);
    for (uint32_t i = 0; i < counts.addressInfoCount; i++) {
        VkDeviceAddress va = addr[i].reportedAddress;
        fprintf(f, "  address[%u] %s va=0x%llx precision=0x%llx\n", i, addr[i].addressType < 7 ? tn[addr[i].addressType] : "?",
                (unsigned long long)va, (unsigned long long)addr[i].addressPrecision);
        /* nearest known buffer by device address */
        pthread_mutex_lock(&g_bc_lock);
        VkDeviceAddress best_lo = 0; uint64_t best_hi_dist = ~0ull; VkDeviceSize best_sz = 0; int inside = 0;
        for (size_t k = 0; k < g_bufs.cap; k++) {
            if (!g_bufs.keys[k]) continue;
            BufInfo *b = (BufInfo *)g_bufs.vals[k];
            if (!b || !b->va) continue;
            MemInfo *m = (MemInfo *)u64map_get(&g_mems, HKEY(b->mem));
            VkDeviceSize sz = m ? m->size - b->offset : 0;
            if (va >= b->va && va < b->va + sz) { inside = 1; best_lo = b->va; best_sz = sz; break; }
            if (va >= b->va && va - b->va < best_hi_dist) { best_hi_dist = va - b->va; best_lo = b->va; best_sz = sz; }
        }
        pthread_mutex_unlock(&g_bc_lock);
        if (inside)
            fprintf(f, "    -> INSIDE known buffer range [0x%llx, +0x%llx)\n", (unsigned long long)best_lo, (unsigned long long)best_sz);
        else if (best_lo)
            fprintf(f, "    -> not in any known buffer; nearest below: 0x%llx (+0x%llx), fault is 0x%llx past its start\n",
                    (unsigned long long)best_lo, (unsigned long long)best_sz, (unsigned long long)best_hi_dist);
        else
            fprintf(f, "    -> below every known buffer address (null/garbage base?)\n");
    }
    for (uint32_t i = 0; i < counts.vendorInfoCount; i++)
        fprintf(f, "  vendor[%u] code=0x%llx data=0x%llx \"%s\"\n", i, (unsigned long long)vend[i].vendorFaultCode,
                (unsigned long long)vend[i].vendorFaultData, vend[i].description);
    if (f != stderr) {
        fflush(f);
        fsync(fileno(f));           /* 2026-11-25: report lost when the whole machine went down */
        fclose(f);
    }
    fprintf(stderr, "mali-compat: GPU fault report written to /tmp/mali-compat-fault.log\n");
}

