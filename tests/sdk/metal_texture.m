#import <Metal/MTLBlitCommandEncoder.h>
#import <Metal/MTLResource.h>
#import <Metal/MTLTexture.h>
#import <Metal/MTLTypes.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdio.h>
#include <string.h>

_Static_assert(sizeof(MTLRegion) == 48 && sizeof(MTLOrigin) == 24, "Metal region ABI");

// Two rows of RGBA pixels in a larger CPU atlas. Only the addressed
// rectangles may change, including between planes of a volume.
static int check_transfer(id<MTLDevice> device, Class descriptorClass, BOOL volume) {
    MTLTextureDescriptor *descriptor = [descriptorClass new];
    descriptor.textureType = volume ? MTLTextureType3D : MTLTextureType2DArray;
    descriptor.pixelFormat = MTLPixelFormatRGBA8Unorm;
    descriptor.width = 4;
    descriptor.height = 4;
    descriptor.depth = volume ? 3 : 1;
    descriptor.arrayLength = volume ? 1 : 2;
    descriptor.storageMode = MTLStorageModeShared;
    descriptor.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [device newTextureWithDescriptor:descriptor];
    if (!texture || texture.textureType != descriptor.textureType ||
        texture.arrayLength != descriptor.arrayLength || texture.depth != descriptor.depth) return 1;

    const NSUInteger slice = volume ? 0 : 1;
    MTLRegion area = volume ? MTLRegionMake3D(1, 1, 1, 2, 2, 2) : MTLRegionMake2D(1, 1, 2, 2);
    uint32_t input[28], output[32], expected[32];
    for (unsigned i = 0; i < 28; ++i) input[i] = 0xff000001 + i;
    memset(expected, 0xab, sizeof expected);
    memset(output, 0xab, sizeof output);
    for (NSUInteger z = 0; z < area.size.depth; ++z)
        for (NSUInteger y = 0; y < area.size.height; ++y)
            memcpy(expected + 1 + z * 16 + y * 5, input + 1 + z * 12 + y * 4, 8);

    [texture replaceRegion:area mipmapLevel:0 slice:slice withBytes:input + 1
               bytesPerRow:16 bytesPerImage:volume ? 48 : 0];
    [texture getBytes:output + 1 bytesPerRow:20 bytesPerImage:volume ? 64 : 0
           fromRegion:area mipmapLevel:0 slice:slice];
    if (memcmp(output, expected, sizeof output)) return 2;

    if (!volume) {
        // Even a read of row padding is observable if the caller maps
        // individual scanlines with an inaccessible page between them.
        mach_vm_address_t base = 0;
        vm_size_t page = 0;
        mach_port_t task = mach_task_self();
        if (host_page_size(mach_host_self(), &page) ||
            mach_vm_allocate(task, &base, 3 * page, VM_FLAGS_ANYWHERE) ||
            mach_vm_protect(task, base + page, page, FALSE, VM_PROT_NONE)) return 5;
        uint64_t *first = (uint64_t *)base, *second = (uint64_t *)(base + 2 * page);
        *first = 0x0102030405060708ULL;
        *second = 0x090a0b0c0d0e0f10ULL;
        [texture replaceRegion:area mipmapLevel:0 withBytes:first bytesPerRow:2 * page];
        *first = *second = 0;
        [texture getBytes:first bytesPerRow:2 * page fromRegion:area mipmapLevel:0];
        if (*first != 0x0102030405060708ULL || *second != 0x090a0b0c0d0e0f10ULL ||
            mach_vm_deallocate(task, base, 3 * page)) return 6;

        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit copyFromTexture:texture sourceSlice:1 sourceLevel:0 sourceOrigin:area.origin sourceSize:area.size
                    toTexture:texture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted || commands.error) return 3;
        memset(output, 0xab, sizeof output);
        [texture getBytes:output + 1 bytesPerRow:20 fromRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0];
        if (memcmp(output, expected, sizeof output)) return 4;
        [(id)queue release];
    }
    [(id)texture release];
    [descriptor release];
    return 0;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            puts("SDK Metal texture skipped (no device)");
            return 0;
        }
        // A build without the Vulkan backend has no descriptor class symbol.
        Class descriptor = NSClassFromString(@"MTLTextureDescriptor");
        if (!descriptor) return 1;
        int status = check_transfer(device, descriptor, NO);
        if (status) return 10 + status;
        status = check_transfer(device, descriptor, YES);
        if (status) return 20 + status;
        puts("SDK Metal texture passed");
    }
    return 0;
}
