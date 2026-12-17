#pragma once

#include <stddef.h>
#include <stdint.h>

uint64_t virt_to_phys(uint64_t va);

/*
 * Return the physical address of a contiguous DMA segment, or zero on error.
 * The caller must keep the allocation and mapping alive until DMA completes.
 */
static inline uint64_t dma_contiguous_phys(const void *buffer, size_t length)
{
    uint64_t virtual_address = (uint64_t)(uintptr_t)buffer;
    if (!virtual_address || !length ||
        (uint64_t)(length - 1) > UINT64_MAX - virtual_address)
        return 0;

    uint64_t physical_address = virt_to_phys(virtual_address);
    if (!physical_address || (uint64_t)(length - 1) > UINT64_MAX - physical_address)
        return 0;

    const size_t page_size = 4096;
    size_t offset = page_size - (size_t)(virtual_address & (page_size - 1));
    while (offset < length) {
        if (virt_to_phys(virtual_address + offset) != physical_address + offset)
            return 0;
        if (length - offset <= page_size)
            break;
        offset += page_size;
    }
    return physical_address;
}
