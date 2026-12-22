#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include "base/string.h"
#include "platform/platform_internal.h"

// Drawing a DrawList with Metal. Everything here belongs to the main loop thread, with two
// exceptions: `layer` is configured by the first thread, and the drawable thread does nothing but
// call nextDrawable on it, which can block for a second while the window cannot be shown, and
// leaves the result in `held_drawable` under the mutex. The main loop thread therefore never waits
// for a drawable longer than it chooses to.

static const char SHADER_SOURCE[] = R"(
#include <metal_stdlib>
using namespace metal;

// DrawInstance of render/draw.h.
struct Instance {
    float2 position;
    float2 size;
    float2 atlas;
    uchar4 color;
    uint kind;
};

struct Frame {
    float2 clip_scale;
};

struct Fragment {
    float4 position [[position]];
    float2 texel;
    float4 color [[flat]];
    uint kind [[flat]];
};

vertex Fragment vertex_main(uint vertex_id [[vertex_id]], uint instance_id [[instance_id]],
                            const device Instance *instances [[buffer(0)]], constant Frame &frame [[buffer(1)]]) {
    Instance instance = instances[instance_id];
    float2 offset = float2(float(vertex_id & 1), float(vertex_id >> 1)) * instance.size;
    Fragment result;
    result.position = float4((instance.position + offset) * frame.clip_scale + float2(-1.0, 1.0), 0.0, 1.0);
    result.texel = instance.atlas + offset;
    result.color = float4(instance.color) / 255.0;
    result.kind = instance.kind;
    return result;
}

static uint2 texel_of(float2 position, texture2d<float> atlas) {
    return min(uint2(max(position, 0.0)), uint2(atlas.get_width() - 1, atlas.get_height() - 1));
}

fragment float4 fragment_main(Fragment in [[stage_in]], texture2d<float> coverage_atlas [[texture(0)]],
                              texture2d<float> color_atlas [[texture(1)]]) {
    if (in.kind == 0) return float4(in.color.rgb, 1.0) * in.color.a;
    if (in.kind == 1) return float4(in.color.rgb, 1.0) * (in.color.a * coverage_atlas.read(texel_of(in.texel, coverage_atlas)).r);
    if (in.kind == 2) return color_atlas.read(texel_of(in.texel, color_atlas)) * in.color.a;
    return float4(0.0);
}
)";

constexpr uint32_t INSTANCE_BUFFER_COUNT = 3;
constexpr uint64_t INSTANCE_BUFFER_SIZE_MINIMUM = 1ull << 16;
constexpr uint32_t ATLAS_TEXTURE_COUNT = 2;
// How long the drawable thread rests after the layer refused a drawable at once.
constexpr uint64_t DRAWABLE_RETRY_NANOSECONDS = 100000000;

// The frame rendered last. It stays complete (instances in their buffer, batches, background) until
// the next one replaces it, so that it can be presented later or again without the application.
struct RenderFrame {
    bool is_valid;
    bool is_pending;   // it has not been given to a drawable yet
    uint32_t buffer_index;
    uint32_t instance_count;
    Color background;
};

static id<MTLDevice> device;
static id<MTLCommandQueue> command_queue;
static id<MTLRenderPipelineState> pipeline;
static id<MTLTexture> atlas_textures[ATLAS_TEXTURE_COUNT];   // coverage, color
static id<MTLBuffer> instance_buffers[INSTANCE_BUFFER_COUNT];
// The command buffer that read each instance buffer last, and the number of its frame.
static id<MTLCommandBuffer> instance_buffer_users[INSTANCE_BUFFER_COUNT];
static uint64_t instance_buffer_frames[INSTANCE_BUFFER_COUNT];
static id<MTLTexture> headless_texture;
static CAMetalLayer *layer;
static id<CAMetalDrawable> held_drawable;   // guarded by the mutex, with PlatformShared.has_drawable
static pthread_t drawable_thread;
static bool has_drawable_thread;
static RenderFrame last_frame;
static Array<DrawBatch> last_batches;
static uint64_t frame_count;
static uint64_t last_render_end_nanoseconds;
static bool has_headless_frame;
static bool is_window_shown;
static uint64_t encode_nanoseconds;
static PlatformTestFrameTimes frame_times;

static void *drawable_thread_run(void *) {
    PlatformShared *shared = &platform_shared;
    pthread_setname_np("cx drawable");
    CAMetalLayer *drawable_layer = layer;
    pthread_mutex_lock(&shared->mutex);
    while (!shared->should_drawable_thread_exit) {
        if (!shared->is_drawable_requested || shared->has_drawable) {
            pthread_cond_wait(&shared->drawable_condition, &shared->mutex);
            continue;
        }
        pthread_mutex_unlock(&shared->mutex);
        id<CAMetalDrawable> drawable = nil;
        @autoreleasepool {
            drawable = [drawable_layer nextDrawable];
        }
        pthread_mutex_lock(&shared->mutex);
        if (drawable != nil) {
            held_drawable = drawable;
            shared->has_drawable = true;
            shared->is_drawable_requested = false;
            pthread_cond_signal(&shared->condition);
        } else if (!shared->should_drawable_thread_exit) {
            // A layer without a size refuses at once; without this rest the thread would spin.
            struct timespec retry_time = {0, (long)DRAWABLE_RETRY_NANOSECONDS};
            pthread_cond_timedwait_relative_np(&shared->drawable_condition, &shared->mutex, &retry_time);
        }
    }
    pthread_mutex_unlock(&shared->mutex);
    return nullptr;
}

bool platform_renderer_create(const PlatformOptions *options, void *metal_layer) {
    PlatformShared *shared = &platform_shared;
    @autoreleasepool {
        device = MTLCreateSystemDefaultDevice();
        if (device == nil) return false;
        command_queue = [device newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:@(SHADER_SOURCE) options:nil error:&error];
        if (command_queue == nil || library == nil) return false;
        MTLRenderPipelineDescriptor *descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = [library newFunctionWithName:@"vertex_main"];
        descriptor.fragmentFunction = [library newFunctionWithName:@"fragment_main"];
        MTLRenderPipelineColorAttachmentDescriptor *attachment = descriptor.colorAttachments[0];
        attachment.pixelFormat = MTLPixelFormatBGRA8Unorm;
        attachment.blendingEnabled = YES;
        attachment.sourceRGBBlendFactor = MTLBlendFactorOne;
        attachment.sourceAlphaBlendFactor = MTLBlendFactorOne;
        attachment.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        attachment.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        pipeline = [device newRenderPipelineStateWithDescriptor:descriptor error:&error];
        if (pipeline == nil) return false;

        // Until the atlas has pixels, glyph instances read a single empty texel.
        MTLPixelFormat formats[ATLAS_TEXTURE_COUNT] = {MTLPixelFormatR8Unorm, MTLPixelFormatBGRA8Unorm};
        for (uint32_t index = 0; index < ATLAS_TEXTURE_COUNT; index += 1) {
            MTLTextureDescriptor *texture_descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:formats[index]
                                                                                                         width:1
                                                                                                        height:1
                                                                                                     mipmapped:NO];
            texture_descriptor.usage = MTLTextureUsageShaderRead;
            atlas_textures[index] = [device newTextureWithDescriptor:texture_descriptor];
            if (atlas_textures[index] == nil) return false;
            const uint8_t empty_texel[4] = {};
            [atlas_textures[index] replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:empty_texel bytesPerRow:4];
        }

        if (options->is_headless) {
            MTLTextureDescriptor *target_descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                                        width:options->headless_width
                                                                                                       height:options->headless_height
                                                                                                    mipmapped:NO];
            target_descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            target_descriptor.storageMode = MTLStorageModeShared;
            headless_texture = [device newTextureWithDescriptor:target_descriptor];
            if (headless_texture == nil) return false;
        } else {
            layer = (__bridge CAMetalLayer *)metal_layer;
            layer.device = device;
            pthread_mutex_lock(&shared->mutex);
            shared->should_drawable_thread_exit = false;
            shared->is_drawable_requested = false;
            shared->has_drawable = false;
            pthread_mutex_unlock(&shared->mutex);
            if (pthread_create(&drawable_thread, nullptr, drawable_thread_run, nullptr) != 0) return false;
            has_drawable_thread = true;
        }
        last_batches = array_create<DrawBatch>(DRAW_BATCH_LIMIT);
    }
    return true;
}

void platform_renderer_destroy() {
    PlatformShared *shared = &platform_shared;
    if (has_drawable_thread) {
        pthread_mutex_lock(&shared->mutex);
        shared->should_drawable_thread_exit = true;
        pthread_cond_signal(&shared->drawable_condition);
        pthread_mutex_unlock(&shared->mutex);
        pthread_join(drawable_thread, nullptr);
        has_drawable_thread = false;
    }
    @autoreleasepool {
        for (uint32_t index = 0; index < INSTANCE_BUFFER_COUNT; index += 1) {
            [instance_buffer_users[index] waitUntilCompleted];
            instance_buffer_users[index] = nil;
            instance_buffers[index] = nil;
            instance_buffer_frames[index] = 0;
        }
        // Its only other users, the drawable thread and the main loop thread, have ended.
        held_drawable = nil;
        pthread_mutex_lock(&shared->mutex);
        shared->has_drawable = false;
        shared->is_drawable_requested = false;
        shared->is_present_requested = false;
        pthread_mutex_unlock(&shared->mutex);
        for (uint32_t index = 0; index < ATLAS_TEXTURE_COUNT; index += 1) atlas_textures[index] = nil;
        headless_texture = nil;
        layer = nil;
        pipeline = nil;
        command_queue = nil;
        device = nil;
    }
    array_destroy(&last_batches);
    last_frame = {};
    frame_count = 0;
    last_render_end_nanoseconds = 0;
    has_headless_frame = false;
    is_window_shown = false;
    frame_times = {};
}

static bool command_buffer_is_completed(id<MTLCommandBuffer> command_buffer) {
    return command_buffer == nil || command_buffer.status >= MTLCommandBufferStatusCompleted;
}

static void frames_wait_until_completed() {
    for (uint32_t index = 0; index < INSTANCE_BUFFER_COUNT; index += 1) {
        if (!command_buffer_is_completed(instance_buffer_users[index])) [instance_buffer_users[index] waitUntilCompleted];
    }
}

// Copies what changed in one texture of the atlas. The GPU may still be drawing earlier frames from
// the texture, so a texture that is kept is only written once those frames are complete.
static void atlas_texture_upload(AtlasTexture *texture, uint32_t texture_index) {
    uint32_t texel_size = texture_index == 0 ? 1 : 4;
    bool is_usable = texture->pixels != nullptr && texture->width > 0 && texture->height > 0 && texture->texel_size == texel_size &&
                     texture->width <= PLATFORM_TEXTURE_SIZE_LIMIT && texture->height <= PLATFORM_TEXTURE_SIZE_LIMIT;
    if (!is_usable) return;
    uint32_t start_x = 0;
    uint32_t start_y = 0;
    uint32_t end_x = texture->width;
    uint32_t end_y = texture->height;
    id<MTLTexture> gpu_texture = atlas_textures[texture_index];
    bool has_changes =
        texture->changed_start_x < texture->changed_end_x && texture->changed_start_y < texture->changed_end_y;
    // The single empty texel stands for a texture that holds no glyph: a copy would take the
    // memory of the whole texture twice, here and on the GPU, for texels that nothing reads.
    if (gpu_texture.width == 1 && gpu_texture.height == 1 && texture->shelf_x == 0 && texture->shelf_y == 0 && !has_changes)
        return;
    if (gpu_texture.width != texture->width || gpu_texture.height != texture->height) {
        MTLPixelFormat format = texture_index == 0 ? MTLPixelFormatR8Unorm : MTLPixelFormatBGRA8Unorm;
        MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                              width:texture->width
                                                                                             height:texture->height
                                                                                          mipmapped:NO];
        descriptor.usage = MTLTextureUsageShaderRead;
        gpu_texture = [device newTextureWithDescriptor:descriptor];
        if (gpu_texture == nil) return;
        atlas_textures[texture_index] = gpu_texture;
    } else {
        start_x = texture->changed_start_x;
        start_y = texture->changed_start_y;
        end_x = minimum(texture->changed_end_x, texture->width);
        end_y = minimum(texture->changed_end_y, texture->height);
        if (start_x < end_x && start_y < end_y) frames_wait_until_completed();
    }
    if (start_x < end_x && start_y < end_y) {
        const uint8_t *pixels = texture->pixels + ((uint64_t)start_y * texture->width + start_x) * texel_size;
        [gpu_texture replaceRegion:MTLRegionMake2D(start_x, start_y, end_x - start_x, end_y - start_y)
                       mipmapLevel:0
                         withBytes:pixels
                       bytesPerRow:(uint64_t)texture->width * texel_size];
    }
    texture->changed_start_x = 0;
    texture->changed_start_y = 0;
    texture->changed_end_x = 0;
    texture->changed_end_y = 0;
}

// An instance buffer no frame on the GPU reads any more. When every one is still being read, waits
// for the frame that started first.
static uint32_t instance_buffer_acquire() {
    uint32_t free_index = INVALID_INDEX;
    uint32_t oldest_index = 0;
    for (uint32_t index = 0; index < INSTANCE_BUFFER_COUNT; index += 1) {
        if (command_buffer_is_completed(instance_buffer_users[index])) {
            // A finished command buffer is let go at once: it may still hold on to its drawable.
            instance_buffer_users[index] = nil;
            if (free_index == INVALID_INDEX) free_index = index;
        } else if (instance_buffer_frames[index] < instance_buffer_frames[oldest_index]) {
            oldest_index = index;
        }
    }
    if (free_index != INVALID_INDEX) return free_index;
    [instance_buffer_users[oldest_index] waitUntilCompleted];
    instance_buffer_users[oldest_index] = nil;
    return oldest_index;
}

static bool instance_buffer_fill(uint32_t buffer_index, const DrawInstance *instances, uint32_t instance_count) {
    uint64_t size = (uint64_t)instance_count * sizeof(DrawInstance);
    if (instance_buffers[buffer_index].length < size) {
        uint64_t buffer_size = INSTANCE_BUFFER_SIZE_MINIMUM;
        while (buffer_size < size) buffer_size *= 2;
        instance_buffers[buffer_index] = [device newBufferWithLength:buffer_size options:MTLResourceStorageModeShared];
        if (instance_buffers[buffer_index] == nil) return false;
    }
    if (size > 0) memcpy(instance_buffers[buffer_index].contents, instances, size);
    return true;
}

// The pixels whose centers lie inside `clip`, cut to the target.
static bool scissor_from_clip(Rectangle clip, uint32_t width, uint32_t height, MTLScissorRect *scissor) {
    double start_x = __builtin_ceil((double)clip.x - 0.5);
    double start_y = __builtin_ceil((double)clip.y - 0.5);
    // The ends are float sums (render/draw.h): a more exact sum can lie on the other side of a
    // pixel center.
    double end_x = __builtin_ceil((double)(clip.x + clip.width) - 0.5);
    double end_y = __builtin_ceil((double)(clip.y + clip.height) - 0.5);
    // Written so that a clip with a NaN is empty; it has to be found before the comparisons below
    // replace it by a bound of the target.
    if (!(start_x < end_x && start_y < end_y)) return false;
    start_x = maximum(start_x, 0.0);
    start_y = maximum(start_y, 0.0);
    end_x = minimum(end_x, (double)width);
    end_y = minimum(end_y, (double)height);
    if (!(start_x < end_x && start_y < end_y)) return false;
    *scissor = {(NSUInteger)start_x, (NSUInteger)start_y, (NSUInteger)(end_x - start_x), (NSUInteger)(end_y - start_y)};
    return true;
}

// Draws last_frame into `target` and presents `drawable` when there is one.
static id<MTLCommandBuffer> frame_encode(id<MTLTexture> target, id<CAMetalDrawable> drawable) {
    const RenderFrame *frame = &last_frame;
    uint32_t width = (uint32_t)target.width;
    uint32_t height = (uint32_t)target.height;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor =
        MTLClearColorMake(frame->background.red / 255.0, frame->background.green / 255.0, frame->background.blue / 255.0, 1.0);
    id<MTLCommandBuffer> command_buffer = [command_queue commandBuffer];
    id<MTLRenderCommandEncoder> encoder = [command_buffer renderCommandEncoderWithDescriptor:pass];
    if (frame->instance_count > 0) {
        float clip_scale[2] = {2.0f / (float)width, -2.0f / (float)height};
        [encoder setRenderPipelineState:pipeline];
        [encoder setVertexBuffer:instance_buffers[frame->buffer_index] offset:0 atIndex:0];
        [encoder setVertexBytes:clip_scale length:sizeof(clip_scale) atIndex:1];
        [encoder setFragmentTexture:atlas_textures[0] atIndex:0];
        [encoder setFragmentTexture:atlas_textures[1] atIndex:1];
        for (uint64_t index = 0; index < last_batches.count; index += 1) {
            const DrawBatch *batch = &last_batches.items[index];
            MTLScissorRect scissor;
            if (batch->first_instance >= frame->instance_count || !scissor_from_clip(batch->clip, width, height, &scissor)) continue;
            uint32_t instance_count = minimum(batch->instance_count, frame->instance_count - batch->first_instance);
            if (instance_count == 0) continue;
            [encoder setScissorRect:scissor];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip
                        vertexStart:0
                        vertexCount:4
                      instanceCount:instance_count
                       baseInstance:batch->first_instance];
        }
    }
    [encoder endEncoding];
    if (drawable != nil) [command_buffer presentDrawable:drawable];
    [command_buffer commit];
    frame_count += 1;
    instance_buffer_users[frame->buffer_index] = command_buffer;
    instance_buffer_frames[frame->buffer_index] = frame_count;
    return command_buffer;
}

// The drawable the drawable thread holds, when it has the size the window has now; otherwise asks
// for one and waits for it until the deadline. Null when none came.
static id<CAMetalDrawable> drawable_take(uint64_t deadline_nanoseconds) {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    for (;;) {
        if (shared->has_drawable) {
            id<CAMetalDrawable> drawable = held_drawable;
            held_drawable = nil;
            shared->has_drawable = false;
            uint32_t width = shared->drawable_width;
            uint32_t height = shared->drawable_height;
            // The drawable is asked for its size, and let go when it was fetched before the window
            // changed its size, without the mutex.
            pthread_mutex_unlock(&shared->mutex);
            if (drawable.texture.width == width && drawable.texture.height == height) return drawable;
            drawable = nil;
            pthread_mutex_lock(&shared->mutex);
            continue;
        }
        shared->is_drawable_requested = true;
        pthread_cond_signal(&shared->drawable_condition);
        if (!platform_condition_wait(deadline_nanoseconds)) break;
    }
    pthread_mutex_unlock(&shared->mutex);
    return nil;
}

static void drawable_request(uint64_t deadline_nanoseconds) {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    shared->is_drawable_requested = !shared->has_drawable;
    pthread_cond_signal(&shared->drawable_condition);
    while (!shared->has_drawable && platform_condition_wait(deadline_nanoseconds)) {
    }
    pthread_mutex_unlock(&shared->mutex);
}

void platform_render(const DrawList *draw_list, GlyphAtlas *atlas, Color background) {
    PlatformShared *shared = &platform_shared;
    if (device == nil) return;
    @autoreleasepool {
        uint64_t start_nanoseconds = time_now_nanoseconds();
        if (atlas != nullptr) {
            atlas_texture_upload(&atlas->coverage, 0);
            atlas_texture_upload(&atlas->color, 1);
        }
        uint32_t buffer_index = instance_buffer_acquire();
        uint32_t instance_count = 0;
        array_clear(&last_batches);
        if (draw_list != nullptr) {
            instance_count = (uint32_t)minimum<uint64_t>(draw_list->instances.count, DRAW_INSTANCE_LIMIT);
            uint64_t batch_count = minimum<uint64_t>(draw_list->batches.count, DRAW_BATCH_LIMIT);
            if (!instance_buffer_fill(buffer_index, draw_list->instances.items, instance_count)) instance_count = 0;
            DrawBatch *batches = array_append(&last_batches, batch_count);
            if (batches != nullptr && batch_count > 0) memcpy(batches, draw_list->batches.items, batch_count * sizeof(DrawBatch));
        }
        last_frame = {true, true, buffer_index, instance_count, background};

        if (headless_texture != nil) {
            id<MTLCommandBuffer> command_buffer = frame_encode(headless_texture, nil);
            encode_nanoseconds = time_now_nanoseconds() - start_nanoseconds;
            [command_buffer waitUntilCompleted];
            last_frame.is_pending = false;
            has_headless_frame = true;
            return;
        }
        uint64_t deadline_nanoseconds = start_nanoseconds + shared->refresh_interval_nanoseconds.load();
        pthread_mutex_lock(&shared->mutex);
        // The first frame is drawn before the window is shown, so that it appears with its content.
        bool should_draw = shared->is_window_visible || !is_window_shown;
        // A frame nobody sees stays pending; the first thread asks for it when the window is visible again.
        while (!should_draw && platform_condition_wait(deadline_nanoseconds)) {
        }
        pthread_mutex_unlock(&shared->mutex);
        uint64_t take_start_nanoseconds = time_now_nanoseconds();
        id<CAMetalDrawable> drawable = should_draw ? drawable_take(deadline_nanoseconds) : nil;
        frame_times = {};
        frame_times.drawable_wait_nanoseconds = time_now_nanoseconds() - take_start_nanoseconds;
        if (drawable != nil) {
            frame_encode(drawable.texture, drawable);
            uint64_t present_nanoseconds = time_now_nanoseconds();
            encode_nanoseconds = present_nanoseconds - start_nanoseconds;
            frame_times.is_presented = true;
            frame_times.present_nanoseconds = present_nanoseconds;
            last_frame.is_pending = false;
            // The next drawable is free when the display has taken this frame. Should it not come
            // in time, the next call waits for it.
            drawable_request(deadline_nanoseconds + shared->refresh_interval_nanoseconds.load() / 4);
            frame_times.next_drawable_wait_nanoseconds = time_now_nanoseconds() - present_nanoseconds;
        }
        pthread_mutex_lock(&shared->mutex);
        // A window that is not on a display yet is given drawables without any wait for a refresh,
        // and the loop would spin. Calls that the display paces end a whole interval apart and are
        // not held up by this.
        uint64_t earliest_end_nanoseconds = last_render_end_nanoseconds + shared->refresh_interval_nanoseconds.load() / 4 * 3;
        while (platform_condition_wait(earliest_end_nanoseconds)) {
        }
        last_render_end_nanoseconds = time_now_nanoseconds();
        bool is_window_change_needed = !is_window_shown || memcmp(&shared->background, &background, sizeof(Color)) != 0;
        if (is_window_change_needed) {
            shared->should_show_window = shared->should_show_window || !is_window_shown;
            shared->background = background;
            shared->is_background_changed = true;
        }
        pthread_mutex_unlock(&shared->mutex);
        is_window_shown = true;
        if (is_window_change_needed) platform_window_request_changes();
    }
}

bool platform_renderer_has_work() {
    PlatformShared *shared = &platform_shared;
    if (layer == nil || !last_frame.is_valid) return false;
    return shared->is_present_requested || (last_frame.is_pending && shared->has_drawable && shared->is_window_visible);
}

void platform_renderer_present_pending() {
    PlatformShared *shared = &platform_shared;
    pthread_mutex_lock(&shared->mutex);
    if (shared->is_present_requested) last_frame.is_pending = last_frame.is_valid;
    shared->is_present_requested = false;
    pthread_mutex_unlock(&shared->mutex);
    if (!last_frame.is_pending) return;
    @autoreleasepool {
        id<CAMetalDrawable> drawable = drawable_take(0);
        if (drawable == nil) return;
        frame_encode(drawable.texture, drawable);
        last_frame.is_pending = false;
        drawable_request(0);
    }
}

bool platform_read_frame(Arena *arena, uint8_t **pixels, uint32_t *width, uint32_t *height) {
    if (!has_headless_frame) return false;
    uint32_t frame_width = (uint32_t)headless_texture.width;
    uint32_t frame_height = (uint32_t)headless_texture.height;
    uint64_t row_size = (uint64_t)frame_width * 4;
    uint8_t *frame_pixels = arena_allocate(arena, row_size * frame_height, 16);
    if (frame_pixels == nullptr) return false;
    [headless_texture getBytes:frame_pixels bytesPerRow:row_size fromRegion:MTLRegionMake2D(0, 0, frame_width, frame_height) mipmapLevel:0];
    *pixels = frame_pixels;
    *width = frame_width;
    *height = frame_height;
    return true;
}

uint64_t platform_test_render_encode_nanoseconds() {
    return encode_nanoseconds;
}

uint64_t platform_test_drawn_frame_count() {
    return frame_count;
}

void platform_test_read_frame_times(PlatformTestFrameTimes *times) {
    *times = frame_times;
}

bool platform_save_frame(String png_path) {
    if (png_path.size == 0 || png_path.size >= PLATFORM_PATH_SIZE_LIMIT || string_find_byte(png_path, 0, 0) != INVALID_OFFSET) return false;
    Arena arena = arena_create((uint64_t)headless_texture.width * headless_texture.height * 4 + 16);
    uint8_t *pixels = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    bool is_saved = false;
    if (platform_read_frame(&arena, &pixels, &width, &height)) {
        uint64_t row_size = (uint64_t)width * 4;
        CGColorSpaceRef color_space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGDataProviderRef provider = CGDataProviderCreateWithData(nullptr, pixels, row_size * height, nullptr);
        CGImageRef image = CGImageCreate(width, height, 8, 32, row_size, color_space,
                                         (CGBitmapInfo)kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaNoneSkipFirst, provider,
                                         nullptr, false, kCGRenderingIntentDefault);
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(nullptr, png_path.data, (CFIndex)png_path.size, false);
        CGImageDestinationRef destination = url != nullptr ? CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, nullptr) : nullptr;
        if (destination != nullptr && image != nullptr) {
            CGImageDestinationAddImage(destination, image, nullptr);
            is_saved = CGImageDestinationFinalize(destination);
        }
        if (destination != nullptr) CFRelease(destination);
        if (url != nullptr) CFRelease(url);
        CGImageRelease(image);
        CGDataProviderRelease(provider);
        CGColorSpaceRelease(color_space);
    }
    arena_destroy(&arena);
    return is_saved;
}
