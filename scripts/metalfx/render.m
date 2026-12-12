// ARM64 guest. Render our own scene, call the public MetalFX API, and save
// actual texture readbacks. No host renderer, assets or vendor scaler SDK.
#import <MetalFX/MetalFX.h>
#include <ApplicationServices/ApplicationServices.h>
#include <CoreServices/CoreServices.h>
#include <ImageIO/ImageIO.h>
#include <math.h>
#include <stdio.h>

enum { W = 480, H = 270, X = W * 2, Y = H * 2 };
typedef float Vec __attribute__((ext_vector_type(3)));
typedef struct { unsigned char r, g, b, a; } Pixel;
static Pixel input[H][W], spatial[Y][X], temporal[Y][X], reference[Y][X];
static float depth[H][W], motion[H][W][2];

static float sat(float a) { return a < 0 ? 0 : a > 1 ? 1 : a; }
static float dot(Vec a, Vec b) { return a.x*b.x + a.y*b.y + a.z*b.z; }
static float fract(float a) { return a - __builtin_floorf(a); }
static float ridge(float a) { return __builtin_fabsf(fract(a) - .5f) * 2; }
static Vec mix(Vec a, Vec b, float t) { return a + (b - a) * sat(t); }
static Pixel pack(Vec v) {
    return (Pixel){sat(v.r)*255 + .5f, sat(v.g)*255 + .5f, sat(v.b)*255 + .5f, 255};
}

// A striped sun, two ridgelines and a receding grid give the filters edges
// of different widths and slopes. All colors are perceptual RGB in [0,1].
static Vec sky(Vec ray) {
    float z = __builtin_fabsf(ray.z) + .00001f;
    float u = ray.x/z, v = -ray.y/z;
    float dx = u - .183f, dy = v - .173f, d = dx*dx + dy*dy;
    Vec c = mix((Vec){1,.39f,.39f}, (Vec){.055f,.042f,.20f}, v*2.35f);
    c += (Vec){.41f,.14f,.02f} / (1 + 20*d);
    if (ray.z > 0 && d < .023f && (dy > 0 || fract(v*56) > -dy*3))
        c = mix((Vec){1,.37f,.14f}, (Vec){1,1,.75f}, v*3.4f);
    float peaks = ridge(u*2.7f)*.058f + ridge(u*7.4f)*.024f + ridge(u*21)*.007f;
    if (v < peaks + .022f) c = mix((Vec){.79f,.25f,.40f}, (Vec){.31f,.14f,.39f}, v*9);
    if (v < ridge(u*4.3f)*.05f + ridge(u*14)*.013f) c = (Vec){.20f,.105f,.32f};
    return c;
}

typedef struct { Vec center; float radius; Vec color; } Ball;
static const Ball balls[] = {
    {{-1.26f,.13f,5.25f}, 1.22f, {.10f,.70f,.88f}},
    {{1.84f,.47f,5.60f}, .88f, {.66f,.32f,.92f}},
    {{.35f,.76f,3.83f}, .59f, {1,.42f,.12f}},
};

static Vec scene(float x, float y, float *z) {
    Vec r = {(x-480)/580, (y-246)/580, 1};
    float rr = dot(r,r), distance = r.y > 0 ? 1.35f/r.y : 1.e6f;
    int hit = -1;
    for (int i = 0; i < 3; ++i) {
        Ball b = balls[i];
        float proj = dot(r, b.center);
        float disc = proj*proj - rr*(dot(b.center,b.center) - b.radius*b.radius);
        if (disc < 0) continue;
        float t = (proj - __builtin_sqrtf(disc)) / rr;
        if (t < distance) { hit = i; distance = t; }
    }
    *z = 1 - 1/distance;
    Vec point = distance*r;
    if (hit >= 0) {
        Ball b = balls[hit];
        Vec n = (point-b.center)/b.radius;
        Vec reflected = r - 2*dot(r,n)*n;
        Vec env = reflected.y < 0 ? sky(reflected) :
            mix((Vec){.93f,.38f,.46f}, (Vec){.055f,.04f,.16f}, reflected.y*8);
        float light = sat(dot(n, (Vec){-.50f,-.79f,-.35f}));
        float rim = sat(1 + dot(r,n)/__builtin_sqrtf(rr));
        float shine = sat(dot(n, (Vec){-.31f,-.50f,-.8085f}));
        for (int k = 0; k < 7; ++k) shine *= shine;
        Vec base = b.color * (.14f + light*.93f) + (Vec){.06f,.018f,.12f};
        return mix(base, env, .22f + .78f*rim*rim) + shine + (Vec){.9f,.42f,.24f}*rim*rim;
    }
    if (r.y <= 0) return sky(r);
    float fade = sat(1 - distance*.022f);
    float line = ridge(point.x*1.1f+.5f) < .024f || ridge(point.z*1.1f+.5f) < .024f;
    Vec floor = mix((Vec){.49f,.20f,.41f}, (Vec){.035f,.055f,.155f}, fade);
    floor += (Vec){.08f,.13f,.19f} * (fract(point.x*.55f) < .5f ^ fract(point.z*.55f) < .5f) * fade;
    floor += (Vec){.23f,.65f,.78f} * line*fade;
    for (int i = 0; i < 3; ++i) {
        Vec d = (point - balls[i].center) / balls[i].radius;
        float a = d.x-.36f;
        floor *= .23f + .77f*sat(.7f*(a*a + d.z*d.z) - .3f);
    }
    return floor;
}

static int save(const char *dir, const char *name, void *pixels, int width, int height) {
    CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(pixels, width, height, 8, width*4, rgb, kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(rgb);
    if (!ctx) return 0;
    CGImageRef image = CGBitmapContextCreateImage(ctx);
    CFMutableDataRef png = CFDataCreateMutable(NULL, 0);
    CGImageDestinationRef dest = CGImageDestinationCreateWithData(png, kUTTypePNG, 1, NULL);
    if (!image || !dest) return 0;
    CGImageDestinationAddImage(dest, image, NULL);
    if (!CGImageDestinationFinalize(dest)) return 0;
    char path[1024];
    int n = snprintf(path, sizeof path, "%s/%s.png", dir, name);
    if (n <= 0 || n >= (int)sizeof path) return 0;
    FILE *file = fopen(path, "wb");
    if (!file) return 0;
    size_t size = CFDataGetLength(png);
    int ok = fwrite(CFDataGetBytePtr(png), 1, size, file) == size;
    ok &= fclose(file) == 0;
    CFRelease(dest); CFRelease(png); CGImageRelease(image); CGContextRelease(ctx);
    return ok;
}

static id<MTLTexture> tex(id<MTLDevice> device, MTLPixelFormat format, MTLTextureUsage usage, int w, int h) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
        width:w height:h mipmapped:NO];
    [d setUsage:usage];
    return [device newTextureWithDescriptor:d];
}

static void measure(const char *name, const Pixel *pixels, int scale) {
    double absolute = 0, squared = 0;
    for (int y = 0; y < Y; ++y) for (int x = 0; x < X; ++x) {
        Pixel a = pixels[(y/scale)*(X/scale) + x/scale], b = reference[y][x];
        int dr = a.r - b.r, dg = a.g - b.g, db = a.b - b.b;
        absolute += __builtin_abs(dr) + __builtin_abs(dg) + __builtin_abs(db);
        squared += dr*dr + dg*dg + db*db;
    }
    printf("%s  MAE %.4f  PSNR %.3f dB\n", name, absolute/(3*X*Y), 10*log10(255.*255*3*X*Y/squared));
}

int main(int argc, char **argv) {
    if (argc != 2) return 1;
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (![MTLFXSpatialScalerDescriptor supportsDevice:device] ||
            ![MTLFXTemporalScalerDescriptor supportsDevice:device]) return 77;
        printf("Metal device: %s\n", [[device name] UTF8String]);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        MTLFXSpatialScalerDescriptor *sd = [MTLFXSpatialScalerDescriptor new];
        MTLFXTemporalScalerDescriptor *td = [MTLFXTemporalScalerDescriptor new];
        sd.inputWidth = td.inputWidth = W; sd.inputHeight = td.inputHeight = H;
        sd.outputWidth = td.outputWidth = X; sd.outputHeight = td.outputHeight = Y;
        sd.colorTextureFormat = td.colorTextureFormat = MTLPixelFormatRGBA8Unorm;
        sd.outputTextureFormat = td.outputTextureFormat = MTLPixelFormatRGBA8Unorm;
        sd.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;
        td.depthTextureFormat = MTLPixelFormatR32Float;
        td.motionTextureFormat = MTLPixelFormatRG32Float;
        id<MTLFXSpatialScaler> s = [sd newSpatialScalerWithDevice:device];
        id<MTLFXTemporalScaler> t = [td newTemporalScalerWithDevice:device];
        if (!s || !t || !queue) return 2;
        id<MTLTexture> color = tex(device, sd.colorTextureFormat, t.colorTextureUsage | s.colorTextureUsage, W, H);
        s.colorTexture = t.colorTexture = color;
        s.outputTexture = tex(device, sd.outputTextureFormat, s.outputTextureUsage, X, Y);
        t.outputTexture = tex(device, td.outputTextureFormat, t.outputTextureUsage, X, Y);
        t.depthTexture = tex(device, td.depthTextureFormat, t.depthTextureUsage, W, H);
        t.motionTexture = tex(device, td.motionTextureFormat, t.motionTextureUsage, W, H);
        t.motionVectorScaleX = t.motionVectorScaleY = 1;
        t.preExposure = 1;
        MTLRegion src = MTLRegionMake2D(0,0,W,H), dst = MTLRegionMake2D(0,0,X,Y);
        // Pan by one output pixel per frame. The ninth frame is centered
        // so both scalers receive exactly the same final color texture.
        const int offsets[] = {0, 8, 2, 6, 1, 7, 3, 5, 4};
        for (int frame = 0; frame < 9; ++frame) {
            float jx = (offsets[frame]%3 - 1)/3.f, jy = (offsets[frame]/3 - 1)/3.f;
            t.jitterOffsetX = jx; t.jitterOffsetY = jy; t.reset = frame == 0;
            for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
                input[y][x] = pack(scene(2*x+1 + 2*jx + frame-8, 2*y+1 + 2*jy, &depth[y][x]));
                motion[y][x][0] = .5f;
            }
            [color replaceRegion:src mipmapLevel:0 withBytes:input bytesPerRow:sizeof input[0]];
            [t.depthTexture replaceRegion:src mipmapLevel:0 withBytes:depth bytesPerRow:sizeof depth[0]];
            [t.motionTexture replaceRegion:src mipmapLevel:0 withBytes:motion bytesPerRow:sizeof motion[0]];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            if (frame == 8) [s encodeToCommandBuffer:cb];
            [t encodeToCommandBuffer:cb];
            [cb commit]; [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) return 3;
        }
        [s.outputTexture getBytes:spatial bytesPerRow:sizeof spatial[0] fromRegion:dst mipmapLevel:0];
        [t.outputTexture getBytes:temporal bytesPerRow:sizeof temporal[0] fromRegion:dst mipmapLevel:0];
        for (int y = 0; y < Y; ++y) for (int x = 0; x < X; ++x) {
            Vec sum = {0,0,0}; float z;
            for (int j = 0; j < 4; ++j) for (int i = 0; i < 4; ++i)
                sum += scene(x+(i+.5f)*.25f, y+(j+.5f)*.25f, &z);
            reference[y][x] = pack(sum/16);
        }
        measure("nearest", &input[0][0], 2);
        measure("spatial", &spatial[0][0], 1);
        measure("temporal", &temporal[0][0], 1);
        if (!save(argv[1], "input", input, W, H) || !save(argv[1], "spatial", spatial, X, Y) ||
            !save(argv[1], "temporal", temporal, X, Y) || !save(argv[1], "reference", reference, X, Y)) return 4;
    }
    return 0;
}
