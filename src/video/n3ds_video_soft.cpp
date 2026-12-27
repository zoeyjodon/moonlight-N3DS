/*
 * This file is part of Moonlight Embedded.
 *
 * Copyright (C) 2015 Iwan Timmer
 *
 * Moonlight is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * Moonlight is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Moonlight; if not, see <http://www.gnu.org/licenses/>.
 */

#include "ffmpeg.h"
#include "video.hpp"

#include "../util.h"

#include <3ds.h>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdbool.h>
#include <stdexcept>
#include <unistd.h>

#define SLICES_PER_FRAME 1
#define N3DS_BUFFER_FRAMES 1

static std::unique_ptr<SoftVideoDecoder> instance = nullptr;

SoftVideoDecoder::SoftVideoDecoder(int videoFormat, int width, int height,
                                   int redrawRate, void *context, int drFlags)
    : VideoDecoderBase(width, height) {
    if (width <= 0 || width != image_width || width % 8 ||
        height <= 0 || height != image_height || height % 2) {
        throw std::runtime_error("Unsupported software decoder dimensions");
    }

    if (ffmpeg_init(videoFormat, width, height, 0, N3DS_BUFFER_FRAMES,
                    SLICES_PER_FRAME) < 0) {
        fprintf(stderr, "Couldn't initialize video decoding\n");
        throw std::runtime_error("Couldn't initialize video decoding\n");
    }

    if (y2rInit()) {
        fprintf(stderr, "Failed to initialize Y2R\n");
        throw std::runtime_error("Failed to initialize Y2R\n");
    }
    Y2RU_ConversionParams y2r_parameters{};
    y2r_parameters.input_format = INPUT_YUV420_INDIV_8;
    y2r_parameters.output_format = OUTPUT_RGB_16_565;
    y2r_parameters.rotation = ROTATION_NONE;
    y2r_parameters.block_alignment = BLOCK_LINE;
    y2r_parameters.input_line_width = width;
    y2r_parameters.input_lines = height;
    y2r_parameters.standard_coefficient = COEFFICIENT_ITU_R_BT_709_SCALING;
    y2r_parameters.alpha = 0xFF;
    int status = Y2RU_SetConversionParams(&y2r_parameters);
    if (status) {
        y2rExit();
        throw std::runtime_error("Failed to set Y2RU params");
    }

    rgb_img_buffer = (u8 *)linearAlloc(MOON_CTR_VIDEO_TEX_W *
                                       MOON_CTR_VIDEO_TEX_H * pixel_size);
    if (!rgb_img_buffer) {
        y2rExit();
        throw std::runtime_error("Out of memory");
    }
}

SoftVideoDecoder::~SoftVideoDecoder() {
    ffmpeg_destroy();
    y2rExit();
    linearFree(rgb_img_buffer);
    free(ffmpeg_buffer);
}

int SoftVideoDecoder::_write_yuv_to_framebuffer(const AVFrame &frame) {
    constexpr int conversion_timeout_ms = 10;
    const int width = image_width;
    const int height = image_height;
    const int chroma_width = width / 2;
    const int px_size = pixel_size;
    if ((frame.format != AV_PIX_FMT_YUV420P &&
         frame.format != AV_PIX_FMT_YUVJ420P) ||
        frame.width < width || frame.height < height ||
        !frame.data[0] || !frame.data[1] || !frame.data[2] ||
        frame.linesize[0] < width || frame.linesize[0] > INT16_MAX ||
        frame.linesize[1] < chroma_width || frame.linesize[1] > INT16_MAX ||
        frame.linesize[2] < chroma_width || frame.linesize[2] > INT16_MAX) {
        return DR_OK;
    }

    Handle conversion_finish_event_handle = 0;
    bool transfer_done = false;
    int status = 0;
    u64 start_ticks = svcGetSystemTick();

    status = Y2RU_SetSendingY(frame.data[0], width * height, width,
                              frame.linesize[0] - width);
    if (status) {
        fprintf(stderr, "Y2RU_SetSendingY failed\n");
        goto y2ru_failed;
    }

    status = Y2RU_SetSendingU(frame.data[1], width * height / 4, chroma_width,
                              frame.linesize[1] - chroma_width);
    if (status) {
        fprintf(stderr, "Y2RU_SetSendingU failed\n");
        goto y2ru_failed;
    }

    status = Y2RU_SetSendingV(frame.data[2], width * height / 4, chroma_width,
                              frame.linesize[2] - chroma_width);
    if (status) {
        fprintf(stderr, "Y2RU_SetSendingV failed\n");
        goto y2ru_failed;
    }

    status = Y2RU_SetReceiving(
        rgb_img_buffer, width * height * px_size,
        width * px_size, (MOON_CTR_VIDEO_TEX_W - width) * px_size);
    if (status) {
        fprintf(stderr, "Y2RU_SetReceiving failed\n");
        goto y2ru_failed;
    }

    status = Y2RU_GetTransferEndEvent(&conversion_finish_event_handle);
    if (status) {
        fprintf(stderr, "Y2RU_GetTransferEndEvent failed\n");
        goto y2ru_failed;
    }

    status = Y2RU_StartConversion();
    if (status) {
        svcCloseHandle(conversion_finish_event_handle);
        fprintf(stderr, "Y2RU_StartConversion failed\n");
        goto y2ru_failed;
    }

    svcWaitSynchronization(conversion_finish_event_handle,
                           conversion_timeout_ms * 1000000);
    svcCloseHandle(conversion_finish_event_handle);

    // The interrupt can fire before DMA completes with one-line transfers.
    while (R_SUCCEEDED(Y2RU_IsDoneReceiving(&transfer_done)) && !transfer_done &&
           svcGetSystemTick() - start_ticks <
               static_cast<u64>(SYSCLOCK_ARM11) * conversion_timeout_ms / 1000) {
        svcSleepThread(100000);
    }
    if (!transfer_done) {
        Y2RU_StopConversion();
        return DR_OK;
    }

    renderer_lock.lock();
    renderer->set_perf_decode_ticks(svcGetSystemTick() - start_ticks);
    renderer->write_px_to_framebuffer(rgb_img_buffer);
    renderer_lock.unlock();

    return DR_OK;

y2ru_failed:
    return DR_NEED_IDR;
}

int SoftVideoDecoder::submit_decode_unit(PDECODE_UNIT decodeUnit) {
    PLENTRY entry = decodeUnit->bufferList;
    int length = 0;

    if (decodeUnit->fullLength <= 0 ||
        !ensure_buf_size(&ffmpeg_buffer, &ffmpeg_buffer_size,
                         static_cast<size_t>(decodeUnit->fullLength) +
                             AV_INPUT_BUFFER_PADDING_SIZE)) {
        return DR_NEED_IDR;
    }

    while (entry != NULL) {
        if (!entry->data || entry->length <= 0 ||
            entry->length > decodeUnit->fullLength - length) {
            return DR_NEED_IDR;
        }
        memcpy(static_cast<u8 *>(ffmpeg_buffer) + length, entry->data,
               entry->length);
        length += entry->length;
        entry = entry->next;
    }
    if (length != decodeUnit->fullLength) {
        return DR_NEED_IDR;
    }
    memset(static_cast<u8 *>(ffmpeg_buffer) + length, 0,
           AV_INPUT_BUFFER_PADDING_SIZE);
    if (ffmpeg_decode(static_cast<u8 *>(ffmpeg_buffer), length) < 0) {
        return DR_NEED_IDR;
    }

    const AVFrame *frame = ffmpeg_get_frame(false);
    return frame ? _write_yuv_to_framebuffer(*frame) : DR_OK;
}

static int soft_video_setup(int videoFormat, int width, int height,
                            int redrawRate, void *context, int drFlags) {
    try {
        instance = std::make_unique<SoftVideoDecoder>(
            videoFormat, width, height, redrawRate, context, drFlags);
        return 0;
    } catch (const std::exception &e) {
        ffmpeg_destroy();
        fprintf(stderr, "Failed to initialize N3DS soft decoder: %s\n",
                e.what());
        return -1;
    }
}

static void soft_video_cleanup() { instance = nullptr; }

static int soft_video_submit_decode_unit(PDECODE_UNIT decodeUnit) {
    if (instance == nullptr) {
        return DR_OK;
    }
    return instance->submit_decode_unit(decodeUnit);
}

DECODER_RENDERER_CALLBACKS decoder_callbacks_n3ds = {
    .setup = soft_video_setup,
    .cleanup = soft_video_cleanup,
    .submitDecodeUnit = soft_video_submit_decode_unit,
    .capabilities =
        CAPABILITY_DIRECT_SUBMIT | CAPABILITY_REFERENCE_FRAME_INVALIDATION_AVC,
};
