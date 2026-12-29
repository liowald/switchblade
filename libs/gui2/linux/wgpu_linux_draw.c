// Per-frame Linux wgpu-native rendering: uploads, 3-pass draw, frosted blur, and present.
#define _GNU_SOURCE
#include "wgpu_linux_internal.h"
#include <math.h>
#include <string.h>
#include <time.h>

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000uLL + (uint64_t)ts.tv_nsec / 1000uLL;
}

static void submit_and_release(WGPUQueue queue, WGPUCommandEncoder enc) {
    WGPUCommandBuffer cb = wgpuCommandEncoderFinish(enc, NULL);
    wgpuQueueSubmit(queue, 1, &cb);
    wgpuCommandBufferRelease(cb);
    wgpuCommandEncoderRelease(enc);
}

static void upload_atlas(WGPUQueue queue, WGPUTexture tex, const uint8_t *pixels, uint32_t dim, uint32_t bpp) {
    WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    dst.texture = tex;
    WGPUTexelCopyBufferLayout lay = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
    lay.bytesPerRow = dim * bpp;
    lay.rowsPerImage = dim;
    WGPUExtent3D ext = { dim, dim, 1 };
    wgpuQueueWriteTexture(queue, &dst, pixels, (size_t)dim * dim * bpp, &lay, &ext);
}

static void run_blur_pass(Gui2LinuxGpu *g, WGPUBindGroup bg, WGPUTextureView dst_view, float dx, float dy) {
    BlurUni bu = { .texel_step = { dx, dy } };
    wgpuQueueWriteBuffer(g->queue, g->blur_buf, 0, &bu, sizeof(bu));
    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g->device, NULL);
    WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    ca.view = dst_view; ca.loadOp = WGPULoadOp_Clear; ca.storeOp = WGPUStoreOp_Store;
    WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    rpd.colorAttachmentCount = 1; rpd.colorAttachments = &ca;
    WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(enc, &rpd);
    wgpuRenderPassEncoderSetPipeline(rp, g->blur_pso);
    wgpuRenderPassEncoderSetBindGroup(rp, 0, g->main_bg, 0, NULL);
    wgpuRenderPassEncoderSetBindGroup(rp, 1, bg, 0, NULL);
    wgpuRenderPassEncoderDraw(rp, 3, 1, 0, 0);
    wgpuRenderPassEncoderEnd(rp);
    wgpuRenderPassEncoderRelease(rp);
    submit_and_release(g->queue, enc);
}

uint64_t gui2_linux_gpu_render(
    Gui2LinuxGpu *g,
    const QuadInst *quads, uint32_t quad_count,
    const IconRun *icons, uint32_t icon_count,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    const StrokeInst *strokes, uint64_t stroke_count,
    const ClipRect *clips, uint64_t clip_count,
    bool preview_backdrop
) {
    if (!g || !sb_wgpu_configure_targets(g)) return 0;
    uint64_t t0 = now_us();

    uint32_t frame_clips = clips ? (uint32_t)(clip_count < UI_CLIP_CAP ? clip_count : UI_CLIP_CAP) : 0;
    if (frame_clips) memcpy(g->clip_scratch, clips, (size_t)frame_clips * sizeof(ClipRect));

    // Storage normally emits base strokes followed by overlays. Only repack
    // mixed layers or invalid clips; never let a frame index reach a run.
    uint32_t sn = strokes ? (uint32_t)(stroke_count < MAX_STROKES ? stroke_count : MAX_STROKES) : 0;
    uint32_t base_s_count = 0;
    if (sn && !strokes_direct(strokes, sn, stroke_count, MAX_STROKES, frame_clips, &base_s_count)) {
        uint32_t out = 0;
        for (uint32_t layer = 0; layer < 2; layer++) {
            for (uint32_t i = 0; i < sn; i++) {
                bool ov = (strokes[i].meta[2] & UI_STROKE_OVERLAY) != 0u;
                if (ov == (layer != 0) && clip_ok(strokes[i].meta[0], frame_clips)) {
                    g->stroke_scratch[out++] = strokes[i];
                }
            }
            if (layer == 0) base_s_count = out;
        }
        strokes = g->stroke_scratch;
        sn = out;
    }
    if (sn) wgpuQueueWriteBuffer(g->queue, g->stroke_buf, 0, strokes, (size_t)sn * sizeof(StrokeInst));

    // Partition quads into 3 exact layers matching metal_mac.m:
    //   base: (flags & 12) == 0, hud: (flags & 12) == 8, overlay: (flags & 4) != 0
    uint32_t qn = 0;
    if (!g->headless) {
        // Underlay squircle glass backing matching NSGlassEffectView on macOS, leaving corners cleanly transparent!
        QuadInst bg;
        memset(&bg, 0, sizeof(bg));
        bg.rect = (blood_f32x4){ 0.0f, 0.0f, (float)g->width_pt, (float)g->height_pt };
        bg.kind = 0u;
        bg.flags = 2u; // PANEL_CORNER continuous curve, matching PANEL_RADIUS (22 pt) glass card
        bg.radii = (blood_f16x4){ (_Float16)22.0f, (_Float16)22.0f, (_Float16)22.0f, (_Float16)22.0f };
        if (g->light_bg) {
            bg.fill = (blood_f16x4){ (_Float16)0.84f, (_Float16)0.85f, (_Float16)0.87f, (_Float16)0.96f };
        } else {
            bg.fill = (blood_f16x4){ (_Float16)0.011f, (_Float16)0.012f, (_Float16)0.014f, (_Float16)0.95f };
        }
        g->quad_scratch[qn++] = bg;
    }
    for (uint32_t i = 0; i < quad_count && qn < MAX_QUADS; i++) {
        if (!inst_clip_ok(quads[i].flags, frame_clips)) continue;
        if ((quads[i].kind <= 6u || quads[i].kind == 8u) && (quads[i].flags & 12u) == 0u) g->quad_scratch[qn++] = quads[i];
    }
    uint32_t base_q_count = qn;
    uint32_t hud_q_start = qn;
    for (uint32_t i = 0; i < quad_count && qn < MAX_QUADS; i++) {
        if (!inst_clip_ok(quads[i].flags, frame_clips)) continue;
        if ((quads[i].kind <= 6u || quads[i].kind == 8u) && (quads[i].flags & 12u) == 8u) g->quad_scratch[qn++] = quads[i];
    }
    uint32_t hud_q_count = qn - hud_q_start;
    uint32_t ov_q_start = qn;
    for (uint32_t i = 0; i < quad_count && qn < MAX_QUADS; i++) {
        if (!inst_clip_ok(quads[i].flags, frame_clips)) continue;
        if ((quads[i].flags & 4u) != 0u) g->quad_scratch[qn++] = quads[i];
    }
    uint32_t ov_q_count = qn - ov_q_start;

    FrostUniforms frost[MAX_FROSTED];
    uint32_t frost_n = 0;
    for (uint32_t i = ov_q_start; i < ov_q_start + ov_q_count && frost_n < MAX_FROSTED; i++) {
        const QuadInst *q = &g->quad_scratch[i];
        float fa = (float)q->border[3];
        if (q->kind == 1u || (q->flags & GUI2_QUAD_FROST) == 0u || fa <= 0.004f || q->rect[2] < 1.0f || q->rect[3] < 1.0f) continue;
        frost[frost_n++] = (FrostUniforms){
            .rect = q->rect,
            .viewport_pt = { (float)g->width_pt, (float)g->height_pt },
            .radius = (float)q->radii[0],
            .alpha = fminf(fa, 1.0f),
            .scale = g->scale,
            .squircle = (q->flags & 1u) | ((q->flags & 0x300u) >> 7) | ((q->flags & 2u) << 2),
        };
    }

    uint32_t clip_n = frame_clips;
    bool glyph_dirty = false, icon_dirty = false;
    uint32_t base_i_count = gui2_linux_icon_shape_runs(g->icon, icons, icon_count, text_bytes, text_len, false, g->scale, g->icon_scratch, 0, MAX_ICONS, g->clip_scratch, &clip_n, MAX_CLIPS, frame_clips, &icon_dirty);
    bool icon_dirty2 = false;
    uint32_t ov_i_start = base_i_count;
    uint32_t ov_i_count = gui2_linux_icon_shape_runs(g->icon, icons, icon_count, text_bytes, text_len, true, g->scale, g->icon_scratch, ov_i_start, MAX_ICONS, g->clip_scratch, &clip_n, MAX_CLIPS, frame_clips, &icon_dirty2);
    icon_dirty = icon_dirty || icon_dirty2;

    uint32_t base_g_count = gui2_linux_text_shape_runs(g->text, runs, run_count, text_bytes, text_len, false, g->scale, g->glyph_scratch, 0, MAX_GLYPHS, g->clip_scratch, &clip_n, MAX_CLIPS, frame_clips, &glyph_dirty);
    bool glyph_dirty2 = false;
    uint32_t ov_g_start = base_g_count;
    uint32_t ov_g_count = gui2_linux_text_shape_runs(g->text, runs, run_count, text_bytes, text_len, true, g->scale, g->glyph_scratch, ov_g_start, MAX_GLYPHS, g->clip_scratch, &clip_n, MAX_CLIPS, frame_clips, &glyph_dirty2);
    glyph_dirty = glyph_dirty || glyph_dirty2;

    if (glyph_dirty) upload_atlas(g->queue, g->glyph_tex, gui2_linux_text_atlas_pixels(g->text), GUI2_LINUX_GLYPH_ATLAS_DIM, 1u);
    if (icon_dirty)  upload_atlas(g->queue, g->icon_tex,  gui2_linux_icon_atlas_pixels(g->icon), GUI2_LINUX_ICON_ATLAS_DIM,  4u);

    FrameUniforms u = {
        .viewport_pt = { (float)g->width_pt, (float)g->height_pt },
        .scale = g->scale,
        .frame_ix = g->frame_ix++,
    };
    wgpuQueueWriteBuffer(g->queue, g->uni_buf, 0, &u, sizeof(u));
    if (qn > 0) wgpuQueueWriteBuffer(g->queue, g->quad_buf, 0, g->quad_scratch, (size_t)qn * sizeof(QuadInst));
    if (ov_g_start + ov_g_count > 0) wgpuQueueWriteBuffer(g->queue, g->glyph_buf, 0, g->glyph_scratch, (size_t)(ov_g_start + ov_g_count) * sizeof(GlyphInst));
    if (ov_i_start + ov_i_count > 0) wgpuQueueWriteBuffer(g->queue, g->icon_buf, 0, g->icon_scratch, (size_t)(ov_i_start + ov_i_count) * sizeof(GlyphInst));
    if (clip_n > 0) wgpuQueueWriteBuffer(g->queue, g->clip_buf, 0, g->clip_scratch, (size_t)clip_n * sizeof(ClipRect));

    // Pass 1: Base + HUD layers into target_tex
    // CLI PNGs preview the glass backdrop. Raw offscreen frames preserve alpha.
    WGPUColor clear_col = !preview_backdrop
        ? (WGPUColor){ 0.0, 0.0, 0.0, 0.0 }        // transparent corners on Wayland/X11 compositors
        : (g->light_bg
            ? (WGPUColor){ 0.875, 0.882, 0.896, 1.0 }
            : (WGPUColor){ 0.011, 0.012, 0.014, 1.0 });

    WGPUCommandEncoder enc = wgpuDeviceCreateCommandEncoder(g->device, NULL);
    {
        WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
        ca.view = g->target_view; ca.loadOp = WGPULoadOp_Clear; ca.storeOp = WGPUStoreOp_Store; ca.clearValue = clear_col;
        WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
        rpd.colorAttachmentCount = 1; rpd.colorAttachments = &ca;
        WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(enc, &rpd);
        wgpuRenderPassEncoderSetBindGroup(rp, 0, g->main_bg, 0, NULL);
        if (base_q_count > 0) {
            wgpuRenderPassEncoderSetPipeline(rp, g->quad_pso);
            wgpuRenderPassEncoderDraw(rp, 6, base_q_count, 0, 0);
        }
        if (hud_q_count > 0) {
            wgpuRenderPassEncoderSetPipeline(rp, g->quad_pso);
            wgpuRenderPassEncoderDraw(rp, 6, hud_q_count, 0, hud_q_start);
        }
        if (base_s_count > 0) {
            wgpuRenderPassEncoderSetPipeline(rp, g->stroke_pso);
            wgpuRenderPassEncoderDraw(rp, 6, base_s_count, 0, 0);
        }
        if (base_i_count > 0) {
            wgpuRenderPassEncoderSetPipeline(rp, g->icon_pso);
            wgpuRenderPassEncoderDraw(rp, 6, base_i_count, 0, 0);
        }
        if (base_g_count > 0) {
            wgpuRenderPassEncoderSetPipeline(rp, g->glyph_pso);
            wgpuRenderPassEncoderDraw(rp, 6, base_g_count, 0, 0);
        }
        wgpuRenderPassEncoderEnd(rp);
        wgpuRenderPassEncoderRelease(rp);
    }

    // Pass 2: If any QUAD_FROST overlay exists, run 6-pass separable Gaussian blur on base layer!
    if (frost_n > 0) {
        submit_and_release(g->queue, enc);

        float tx = 1.0f / (float)g->blur_w;
        float ty = 1.0f / (float)g->blur_h;
        static const float spacings[3] = { 1.0f, 2.2f, 3.8f };
        for (int p = 0; p < 3; p++) {
            run_blur_pass(g, p == 0 ? g->blur_bg[0] : g->blur_bg[2], g->blur_view[0], tx * spacings[p], 0.0f);
            run_blur_pass(g, g->blur_bg[1], g->blur_view[1], 0.0f, ty * spacings[p]);
        }

        for (uint32_t fi = 0; fi < frost_n; fi++) {
            wgpuQueueWriteBuffer(g->queue, g->frost_buf, 0, &frost[fi], sizeof(FrostUniforms));
            WGPUCommandEncoder ef = wgpuDeviceCreateCommandEncoder(g->device, NULL);
            WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
            ca.view = g->target_view; ca.loadOp = WGPULoadOp_Load; ca.storeOp = WGPUStoreOp_Store;
            WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
            rpd.colorAttachmentCount = 1; rpd.colorAttachments = &ca;
            WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(ef, &rpd);
            wgpuRenderPassEncoderSetPipeline(rp, g->frost_pso);
            wgpuRenderPassEncoderSetBindGroup(rp, 0, g->main_bg, 0, NULL);
            wgpuRenderPassEncoderSetBindGroup(rp, 1, g->blur_bg[2], 0, NULL);
            wgpuRenderPassEncoderSetBindGroup(rp, 2, g->frost_bg, 0, NULL);
            wgpuRenderPassEncoderDraw(rp, 6, 1, 0, 0);
            wgpuRenderPassEncoderEnd(rp); wgpuRenderPassEncoderRelease(rp);
            submit_and_release(g->queue, ef);
        }
        enc = wgpuDeviceCreateCommandEncoder(g->device, NULL);
    }

    // Pass 3: Overlay layer (footer keycaps, Cmd+K actions popover quads + icons + glyphs)
    if (sn > base_s_count || ov_q_count > 0 || ov_i_count > 0 || ov_g_count > 0) {
        WGPURenderPassColorAttachment ca = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
        ca.view = g->target_view; ca.loadOp = WGPULoadOp_Load; ca.storeOp = WGPUStoreOp_Store;
        WGPURenderPassDescriptor rpd = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
        rpd.colorAttachmentCount = 1; rpd.colorAttachments = &ca;
        WGPURenderPassEncoder rp = wgpuCommandEncoderBeginRenderPass(enc, &rpd);
        wgpuRenderPassEncoderSetBindGroup(rp, 0, g->main_bg, 0, NULL);
        if (ov_q_count > 0) {
            wgpuRenderPassEncoderSetPipeline(rp, g->quad_pso);
            wgpuRenderPassEncoderDraw(rp, 6, ov_q_count, 0, ov_q_start);
        }
        if (sn > base_s_count) {
            wgpuRenderPassEncoderSetPipeline(rp, g->stroke_pso);
            wgpuRenderPassEncoderDraw(rp, 6, sn - base_s_count, 0, base_s_count);
        }
        if (ov_i_count > 0) {
            wgpuRenderPassEncoderSetPipeline(rp, g->icon_pso);
            wgpuRenderPassEncoderDraw(rp, 6, ov_i_count, 0, ov_i_start);
        }
        if (ov_g_count > 0) {
            wgpuRenderPassEncoderSetPipeline(rp, g->glyph_pso);
            wgpuRenderPassEncoderDraw(rp, 6, ov_g_count, 0, ov_g_start);
        }
        wgpuRenderPassEncoderEnd(rp);
        wgpuRenderPassEncoderRelease(rp);
    }

    // Present to Wayland/XCB swapchain if live window
    if (!g->headless && g->surface) {
        WGPUSurfaceTexture stex = { 0 };
        wgpuSurfaceGetCurrentTexture(g->surface, &stex);
        if (stex.status == WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal ||
            stex.status == WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal) {
            uint32_t sw = wgpuTextureGetWidth(stex.texture);
            uint32_t sh = wgpuTextureGetHeight(stex.texture);
            uint32_t cw = g->px_w < sw ? g->px_w : sw;
            uint32_t ch = g->px_h < sh ? g->px_h : sh;
            WGPUTexelCopyTextureInfo s = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT; s.texture = g->target_tex;
            WGPUTexelCopyTextureInfo d = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT; d.texture = stex.texture;
            WGPUExtent3D ext = { cw, ch, 1 };
            if (cw > 0 && ch > 0) wgpuCommandEncoderCopyTextureToTexture(enc, &s, &d, &ext);
            WGPUCommandBuffer cb = wgpuCommandEncoderFinish(enc, NULL);
            wgpuQueueSubmit(g->queue, 1, &cb);
            wgpuSurfacePresent(g->surface);
            wgpuCommandBufferRelease(cb);
            wgpuTextureRelease(stex.texture);
        } else {
            if (stex.texture) wgpuTextureRelease(stex.texture);
            WGPUCommandBuffer cb = wgpuCommandEncoderFinish(enc, NULL);
            wgpuQueueSubmit(g->queue, 1, &cb);
            wgpuCommandBufferRelease(cb);
            if (stex.status == WGPUSurfaceGetCurrentTextureStatus_Outdated ||
                stex.status == WGPUSurfaceGetCurrentTextureStatus_Lost) {
                g->surface_configured = false;
                sb_wgpu_configure_targets(g);
            }
        }
        wgpuCommandEncoderRelease(enc);
    } else {
        WGPUCommandBuffer cb = wgpuCommandEncoderFinish(enc, NULL);
        wgpuQueueSubmit(g->queue, 1, &cb);
        wgpuCommandBufferRelease(cb);
        wgpuCommandEncoderRelease(enc);
        wgpuDevicePoll(g->device, true, NULL);
    }
    return now_us() - t0;
}
