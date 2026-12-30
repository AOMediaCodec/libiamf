/*
 * Copyright (c) 2025, Alliance for Open Media. All rights reserved
 *
 * This source code is subject to the terms of the BSD 3-Clause Clear License
 * and the Alliance for Open Media Patent License 1.0. If the BSD 3-Clause Clear
 * License was not distributed with this source code in the LICENSE file, you
 * can obtain one at www.aomedia.org/license/software-license/bsd-3-c-c. If the
 * Alliance for Open Media Patent License 1.0 was not distributed with this
 * source code in the PATENTS file, you can obtain one at
 * www.aomedia.org/license/patent.
 */

/**
 * @file IAMF_element_stream.h
 * @brief IAMF element stream APIs.
 *
 * An element stream session extracts the data of Audio Elements from an
 * IAMF OBU bitstream, with the Audio Element id (NOT the mix presentation
 * id) as the core of the whole processing. Multiple Audio Elements can be
 * extracted from ONE session: call @ref IAMF_element_stream_process with a
 * different element_id each time. Two data forms are supported per element:
 *   - IAMF_ELEMENT_DATA_PCM            : element PCM, int16 interleaved
 *                                        (interleave, quantization and the
 *                                        trim application are done by the
 *                                        session)
 *   - IAMF_ELEMENT_DATA_AUDIO_FRAME_OBU: raw Audio Frame OBU payloads.
 * Per-element states (substream routing, access units, codec
 * reconstructors, delivered blocks) are fully independent: extracting one
 * element never disturbs another, and the same fragment may be re-fed for
 * another element (the OBU parser keeps no input state across calls).
 * Currently only scene-based (Ambisonics) elements are supported.
 * @version 0.3
 * @date Created 12/25/2025
 **/

#ifndef __IAMF_ELEMENT_STREAM_H__
#define __IAMF_ELEMENT_STREAM_H__

#include <stdint.h>

#include "IAMF_decoder.h" /* iamf_audio_element_info_t */

#ifdef __cplusplus
extern "C" {
#endif

/** Upper bound of substreams in one Audio Element (4th order Ambisonics). */
#define IAMF_MAX_ELEMENT_SUBSTREAMS 25

/** The data form of one element frame delivered by @ref iamf_element_stream_t.
 */
typedef enum IAMF_ElementDataType {
  IAMF_ELEMENT_DATA_PCM = 0,         /**< Element PCM, int16 interleaved
                                          (trim applied by the session). */
  IAMF_ELEMENT_DATA_AUDIO_FRAME_OBU, /**< Audio Frame OBU payloads. */
} IAMF_ElementDataType;

/** One Audio Frame OBU payload of the target element (OBU data form). */
typedef struct IamfElementObuFrame {
  uint32_t substream_id; /**< The substream this frame belongs to. */
  const uint8_t *data;   /**< Compressed audio payload. */
  uint32_t size;         /**< Payload size in bytes. */
  uint32_t trim_start;   /**< num_samples_to_trim_at_start. */
  uint32_t trim_end;     /**< num_samples_to_trim_at_end. */
} iamf_element_obu_frame_t;

/** One element frame (the "out" of the frame-in-frame-out process). */
typedef struct IamfElementStreamData {
  uint32_t element_id;       /**< Target Audio Element id. */
  IAMF_ElementDataType type; /**< Which union member is valid. */
  union {
    struct {
      uint32_t sample_rate;  /**< Codec native sample rate. */
      uint32_t num_channels; /**< e.g. 1st order Ambisonics = 4. */
      uint32_t num_samples;  /**< Valid samples per channel in this frame
                                   (the session has already applied the
                                   trimming). */
      /** int16 interleaved PCM: s0[c0..cN-1] s1[c0..cN-1] ...
          Valid until the next process call for the SAME element. */
      const int16_t *interleaved;
    } pcm;
    struct {
      uint32_t num_frames; /**< Frames of this access unit. */
      iamf_element_obu_frame_t frames[IAMF_MAX_ELEMENT_SUBSTREAMS];
    } obu;
  };
} iamf_element_stream_data_t;

typedef struct IAMF_ElementStream *IAMF_ElementStreamHandle;

/**
 * @brief Open an element stream session.
 * @return The session handle, or NULL on failure.
 */
IAMF_ElementStreamHandle IAMF_element_stream_open(void);

/**
 * @brief Close the session and release all resources.
 * @param [in] handle : the session handle.
 * @return @ref IAErrCode.
 */
int IAMF_element_stream_close(IAMF_ElementStreamHandle handle);

/**
 * @brief Get the information of all Audio Elements found in the bitstream.
 *
 * Descriptor OBUs (IA Sequence Header / Codec Config / Audio Element) are
 * collected by @ref IAMF_element_stream_process. This API can be called at
 * any time to enumerate what has been collected so far.
 *
 * @param [in] handle : the session handle.
 * @param [in,out] infos : caller allocated array to receive the element
 *                         information. May be NULL to query the count only.
 * @param [in,out] count : [in] capacity of infos; [out] actual element count.
 * @return IAMF_OK on success;
 *         IAMF_ERR_PENDING if no Audio Element has been collected yet (keep
 *         feeding bitstream and try again);
 *         IAMF_ERR_BAD_ARG on invalid arguments.
 * @note The returned information is owned by the infos array itself (plain
 *       values), no extra free call is needed.
 */
int IAMF_element_stream_get_elements(IAMF_ElementStreamHandle handle,
                                     iamf_audio_element_info_t *infos,
                                     uint32_t *count);

/**
 * @brief     Feed the descriptor OBUs of the bitstream (the configure phase).
 *
 * Only IA Sequence Header / Codec Config / Audio Element OBUs are
 * collected. Mix Presentation and Parameter Block OBUs are ignored: this
 * session is element centric and never requires a mix presentation. When
 * the first Audio Frame OBU is met, the function stops and that OBU is NOT
 * consumed (@p rsize excludes it): feed the remainder to
 * @ref IAMF_element_stream_process.
 *
 * @param     [in] handle : the session handle.
 * @param     [in] data : bitstream fragment with descriptor OBUs. For a raw
 *                        OBU stream the whole file can be fed: the function
 *                        stops by itself at the first frame OBU.
 * @param     [in] size : the size in bytes of @p data.
 * @param     [out] rsize : consumed bytes of this call. May be NULL.
 * @return    1: a frame OBU was met, the descriptor phase is finished;
 *            IAMF_OK: the input was consumed, no frame OBU met yet (call
 *            again if more descriptors may follow);
 *            IAMF_ERR_BUFFER_TOO_SMALL: the fragment is too small (feed
 *            more data);
 *            IAMF_ERR_BAD_ARG on invalid arguments.
 * @note      Call @ref IAMF_element_stream_get_elements afterwards to
 *            enumerate the collected elements and pick the target id.
 */
int IAMF_element_stream_configure(IAMF_ElementStreamHandle handle,
                                  const uint8_t *data, uint32_t size,
                                  uint32_t *rsize);

/**
 * @brief Process Audio Frame OBUs: one element frame in, one element frame
 * out (the extraction phase).
 *
 * Audio Frame OBUs are routed by substream id to the element named by
 * @p element_id. Frames of the other elements are dropped. When the data of
 * that element for one access unit is complete, exactly one element frame
 * is delivered through @p out and the call returns IAMF_OK; @p rsize tells
 * how many input bytes were consumed (feed the remainder next time).
 *
 * Multiple Audio Elements can be extracted from the same session: call
 * this function again with another element_id. The same fragment may be
 * re-fed for another element: the parser keeps no input state between
 * calls, and every element owns its substream routing, access unit stash,
 * reconstructor and delivered block. The data form is locked per element
 * once its target is established (the first Audio Frame OBU of it): a
 * later call with the same element_id but a different @p type fails.
 *
 * @param [in] handle : the session handle.
 * @param [in] element_id : target Audio Element id. May differ from call to
 *                          call; per-element states are independent.
 * @param [in] type : the wanted data form of the element.
 * @param [in] data : bitstream fragment with Audio Frame OBUs (a temporal
 *                    delimiter is allowed and skipped). Descriptor OBUs are
 *                    NOT collected here: see @ref
 *                    IAMF_element_stream_configure. NULL to flush.
 * @param [in] size : the size in bytes of @p data.
 * @param [out] rsize : consumed bytes of this call. May be NULL.
 * @param [out] out : one element frame. Pointers inside are valid until the
 *                    next call of this function for the SAME element.
 * @return IAMF_OK: one element frame delivered;
 *         IAMF_ERR_PENDING: input consumed, no element frame ready yet;
 *         IAMF_ERR_BUFFER_TOO_SMALL: fragment too small (feed more);
 *         IAMF_ERR_BAD_ARG: element id not found in the collected
 *         descriptors (or invalid arguments);
 *         IAMF_ERR_INVALID_STATE: called before any descriptor was
 *         collected, or the type of an established element was changed;
 *         IAMF_ERR_UNIMPLEMENTED: element is not scene-based (Ambisonics).
 * @note data == NULL (flush) is only meaningful for IAMF_ELEMENT_DATA_PCM:
 *       it delivers the samples left in the codec delay of the element
 *       named by @p element_id, then returns IAMF_ERR_PENDING when nothing
 *       more is available.
 * @note a fully trimmed PCM frame (e.g. codec priming, all samples marked
 *       for trimming) is NOT delivered: the parsing just continues.
 */
int IAMF_element_stream_process(IAMF_ElementStreamHandle handle,
                                uint32_t element_id, IAMF_ElementDataType type,
                                const uint8_t *data, uint32_t size,
                                uint32_t *rsize,
                                iamf_element_stream_data_t *out);

#ifdef __cplusplus
}
#endif

#endif /* __IAMF_ELEMENT_STREAM_H__ */
