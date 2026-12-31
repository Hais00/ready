// SPDX-License-Identifier: GPL-3.0-only
// CPU-only. Compile with the configured, patched Wine tree.
#undef NDEBUG
#include <assert.h>
#include <sys/mman.h>
#include <mach/mach_vm.h>

// A normal test process has no access to the first 4 GiB on Apple
// Silicon. Translate only the destination at the Mach boundary. Wine
// sees its own low reservation and the kernel performs the real remap.
static mach_vm_address_t backing, address = 0x20000000;
static mach_vm_address_t *translate( mach_vm_address_t *target )
{
    assert( *target == address && backing );
    return &backing;
}
#define mach_vm_remap(task, at, ...) mach_vm_remap( task, translate( at ), __VA_ARGS__ )
#include "vulkan.c"
#undef mach_vm_remap

ULONG_PTR zero_bits = UINT32_MAX;
static void *low, *source;
static size_t bytes;
static unsigned mappings, releases, unmaps, freed;
static int fail_reservation, fail_release;
static VkResult map_status;

NTSTATUS WINAPI NtAllocateVirtualMemory( HANDLE process, void **base, ULONG_PTR mask, SIZE_T *size,
                                         ULONG type, ULONG protect )
{
    assert( !low && !*base && mask == zero_bits && *size == bytes );
    assert( process == GetCurrentProcess() && type == MEM_COMMIT && protect == PAGE_READWRITE );
    if (fail_reservation) return STATUS_NO_MEMORY;
    backing = (mach_vm_address_t)mmap( NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0 );
    assert( backing != (mach_vm_address_t)MAP_FAILED );
    low = *base = (void *)address;
    return 0;
}

NTSTATUS WINAPI NtFreeVirtualMemory( HANDLE process, void **base, SIZE_T *size, ULONG type )
{
    assert( process == GetCurrentProcess() && low && *base == low && !*size && type == MEM_RELEASE );
    if (fail_release) return STATUS_UNABLE_TO_FREE_VM;
    assert( !munmap( (void *)backing, bytes ) );
    backing = 0;
    low = NULL;
    ++releases;
    return 0;
}

static VkResult driver_map( VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize length,
                            VkMemoryMapFlags flags, void **mapped )
{
    assert( device && memory && !offset && length == VK_WHOLE_SIZE && !flags );
    if (map_status) return map_status;
    ++mappings;
    *mapped = source;
    return VK_SUCCESS;
}

static void driver_unmap( VkDevice device, VkDeviceMemory memory )
{
    assert( device && memory && !low );
    ++unmaps;
}

int __cdecl __wine_dbg_header( enum __wine_debug_class cls, struct __wine_debug_channel *channel, const char *function )
{
    return -1;
}

int __cdecl __wine_dbg_output( const char *message )
{
    return 0;
}

NTSTATUS d3dkmt_destroy_resource( D3DKMT_HANDLE h ) { assert( !h ); return 0; }
NTSTATUS d3dkmt_destroy_mutex( D3DKMT_HANDLE h ) { assert( !h ); return 0; }
NTSTATUS d3dkmt_destroy_sync( D3DKMT_HANDLE h ) { assert( !h ); return 0; }
NTSTATUS WINAPI NtClose( HANDLE h ) { abort(); }
TEB * WINAPI NtCurrentTeb(void) { static TEB teb; return &teb; }

static void driver_free( VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks *allocator )
{
    assert( device && memory && !allocator && !low && !backing && mappings == unmaps );
    ++freed;
}

static void remove_memory( struct vulkan_instance *instance, struct vulkan_object *obj )
{
    assert( instance && obj );
}

int main(void)
{
    struct vulkan_device device = {.p_vkMapMemory = driver_map, .p_vkUnmapMemory = driver_unmap,
                                   .p_vkFreeMemory = driver_free};
    struct vulkan_instance instance = {.p_remove_object = remove_memory};
    struct vulkan_physical_device physical = {.instance = &instance, .map_placed_align = 65536};
    struct VkDevice_T client = {0};
    VkMemoryAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    VkMemoryAllocateFlagsInfo flags = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    VkImportMemoryFdInfoKHR imported = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
    const SIZE_T page = getpagesize(), sizes[] = {1, 4095, 4096, page - 1, page, page + 1, 12 << 20};
    void *result = NULL;
    vulkan_object_init_ptr( &device.obj, 1, &client.obj );
    device.physical_device = &physical;

    for (unsigned i = 0; i < ARRAY_SIZE(sizes); ++i)
    {
        struct device_memory *block = calloc( 1, sizeof(*block) );
        const SIZE_T length = sizes[i];
        VkDeviceMemory handle;
        assert( block );
        vulkan_object_init( &block->obj.obj, 2 );
        handle = block->obj.client.device_memory;
        alloc.pNext = &flags;
        alloc.allocationSize = block->requested_size = length;
        bytes = block->size = wow64_allocation_size( &alloc );
        assert( bytes >= length && bytes - length < page && !(bytes % page) );
        source = mmap( NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0 );
        assert( source != MAP_FAILED );
        assert( win32u_vkMapMemory( &client, handle, length, 1, 0, &result ) == VK_ERROR_MEMORY_MAP_FAILED );
        assert( win32u_vkMapMemory( &client, handle, length - 1, 2, 0, &result ) == VK_ERROR_MEMORY_MAP_FAILED );
        for (unsigned pass = 0; pass < 3; ++pass)
        {
            SIZE_T offset = pass == 1 ? length - 1 : 0;
            assert( win32u_vkMapMemory( &client, handle, offset, VK_WHOLE_SIZE, 0, &result ) == VK_SUCCESS );
            assert( result == (char *)low + offset && (UINT_PTR)result <= UINT32_MAX );
            assert( win32u_vkMapMemory( &client, handle, 0, VK_WHOLE_SIZE, 0, &result ) == VK_ERROR_MEMORY_MAP_FAILED );
            ((volatile char *)source)[offset] = 12;
            assert( ((volatile char *)backing)[offset] == 12 );
            ((volatile char *)backing)[offset] = 34;
            assert( ((volatile char *)source)[offset] == 34 );
            if (pass == 2) win32u_vkFreeMemory( &client, handle, NULL );
            else win32u_vkUnmapMemory( &client, handle );
            assert( !low && !backing && mappings == unmaps && releases == unmaps );
        }
        assert( !munmap( source, bytes ) );
    }
    assert( freed == ARRAY_SIZE(sizes) );
    {
        struct device_memory block = {.requested_size = page, .size = page};
        VkMemoryMapInfoKHR info = {.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR, .size = VK_WHOLE_SIZE};
        vulkan_object_init( &block.obj.obj, 2 );
        info.memory = block.obj.client.device_memory;
        bytes = page;
        alloc.allocationSize = page - 1;
        flags.pNext = &imported;
        block.size = block.requested_size = wow64_allocation_size( &alloc );
        assert( block.size == page - 1 );
        assert( win32u_vkMapMemory2KHR( &client, &info, &result ) == VK_ERROR_MEMORY_MAP_FAILED );
        alloc.allocationSize = UINT64_MAX;
        assert( wow64_allocation_size( &alloc ) == UINT64_MAX );
        block.size = block.requested_size = UINT64_C(1) << 32;
        assert( win32u_vkMapMemory2KHR( &client, &info, &result ) == VK_ERROR_OUT_OF_HOST_MEMORY );
        block.size = block.requested_size = page;
        fail_reservation = 1;
        assert( win32u_vkMapMemory2KHR( &client, &info, &result ) == VK_ERROR_OUT_OF_HOST_MEMORY );
        fail_reservation = 0;
        address = (UINT64_C(1) << 32) - page / 2;
        assert( win32u_vkMapMemory2KHR( &client, &info, &result ) == VK_ERROR_OUT_OF_HOST_MEMORY );
        address = UINT64_C(1) << 32;
        assert( win32u_vkMapMemory2KHR( &client, &info, &result ) == VK_ERROR_OUT_OF_HOST_MEMORY );
        address = 0x20000000;
        map_status = VK_ERROR_DEVICE_LOST;
        assert( win32u_vkMapMemory2KHR( &client, &info, &result ) == map_status );
        map_status = VK_SUCCESS;
        source = (void *)1;
        assert( win32u_vkMapMemory2KHR( &client, &info, &result ) == VK_ERROR_MEMORY_MAP_FAILED );
        source = mmap( NULL, bytes, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0 );
        assert( source != MAP_FAILED );
        assert( win32u_vkMapMemory2KHR( &client, &info, &result ) == VK_ERROR_MEMORY_MAP_FAILED );
        assert( !low && !block.vm_map && mappings == unmaps );
        assert( !mprotect( source, bytes, PROT_READ | PROT_WRITE ) );
        assert( win32u_vkMapMemory2KHR( &client, &info, &result ) == VK_SUCCESS );
        fail_release = 1;
        assert( unmap_wow64_view( &device, &block ) == VK_ERROR_MEMORY_MAP_FAILED );
        assert( low && block.vm_map && mappings == unmaps + 1 );
        fail_release = 0;
        assert( unmap_wow64_view( &device, &block ) == VK_SUCCESS );
        zero_bits = physical.map_placed_align = 0;
        assert( win32u_vkMapMemory2KHR( &client, &info, &result ) == VK_SUCCESS );
        assert( result == source && !low && !block.vm_map );
        win32u_vkUnmapMemory( &client, info.memory );
        assert( !munmap( source, bytes ) && mappings == unmaps );
    }
    puts( "WoW64 Vulkan mappings ok" );
}
