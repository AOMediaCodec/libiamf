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
 * @file iamf_element_stream.c
 * @brief IAMF element stream implementation.
 *
 * The session is element centric: the parser collects descriptor OBUs into
 * the database, Audio Frame OBUs are routed by substream id to the target
 * element states, and the delivered data never touches the mix presentation
 * / renderer / post processor path.
 *
 * The PCM data form is delivered as int16 interleaved: the session applies
 * the trimming, interleave and quantization itself (the same convention as
 * the decoder output, see iamf_audio_block_copy_data), so a consumer gets
 * raw WAV-ready samples with no conversion to write.
 *
 * Multiple Audio Elements can be extracted from ONE session: every call of
 * IAMF_element_stream_process works on the element named by its element_id
 * argument, and per-element states (substream routing, stashed access units,
 * codec reconstructors, delivered blocks) are kept independent from each
 * other. The same fragment may be re-fed for another element: the OBU parser
 * keeps no input state across calls.
 * @see IAMF_element_stream.h
 * @version 0.3
 * @date Created 12/25/2025
 **/

#include "IAMF_element_stream.h"

#include <stdlib.h>
#include <string.h>

#include "carray.h"
#include "clog.h"
#include "iamf_audio_block.h"
#include "iamf_database.h"
#include "iamf_element_reconstructor.h"
#include "iamf_layout.h"
#include "iamf_obu_all.h"
#include "iamf_obu_parser.h"
#include "iamf_private_definitions.h"
#include "iamf_string.h"

#undef def_log_tag
#define def_log_tag "IAMF_ES"

// =============================================================================
// Private Structure
// =============================================================================

/** Which phase the session is in: descriptor collecting or extraction. */
enum {
  ck_es_mode_configure = 0,
  ck_es_mode_process,
};

/** Upper bound of Audio Elements extractable from one session. Set to the
 *  maximum element count an IAMF stream may carry. */
#define IAMF_ES_MAX_ELEMENTS 28

/** Per-element state: everything the old single-target session held, but
 *  scoped to one Audio Element. Index in elements[] is the acquire order. */
typedef struct IamfEsElement {
  uint32_t element_id;       /* The element this state belongs to. */
  IAMF_ElementDataType type; /* Wanted data form; locked after target_init. */
  int target_init;           /* Set when the element is established. */
  int failed;                /* Error code of this element (0 = none). */

  uint32_t sample_rate;  /* Cached for the PCM data form. */
  uint32_t num_channels; /* The element channel count. */

  /* Target element substreams, in Audio Element OBU order. */
  uint32_t sub_ids[IAMF_MAX_ELEMENT_SUBSTREAMS];
  uint32_t sub_count;

  /* OBU mode: frames of the access unit being collected (owned). */
  iamf_audio_frame_obu_t *obus[IAMF_MAX_ELEMENT_SUBSTREAMS];
  uint32_t obu_count;

  /* PCM mode: the reconstructor of this element only (one element inside,
     so frames of the other elements are dropped by its own routing). */
  iamf_element_reconstructor_t *rec;

  /* PCM mode: last delivered block (owned, keeps the planar source alive
     for the interleaved data delivered with it). */
  iamf_audio_block_t *pcm_block;

  /* PCM mode: scratch for the trimmed planar region (no copy when the
     frame has no trimming). */
  float *planar_buf;
  uint32_t planar_cap; /* in floats */

  /* PCM mode: the int16 interleaved output of the last delivered frame. */
  int16_t *pcm_out;
  uint32_t pcm_out_cap; /* in int16 samples */
} iamf_es_element_t;

typedef struct IAMF_ElementStream {
  iamf_obu_parser_t *parser;
  iamf_database_t database;

  /* Per-element states, in acquire order. */
  iamf_es_element_t elements[IAMF_ES_MAX_ELEMENTS];
  uint32_t element_count;

  int mode; /* ck_es_mode_*: how the parser callback treats each OBU. */

  /* Per process() call state. */
  iamf_es_element_t *current; /* The element this call works on. */
  iamf_element_stream_data_t *out;
  int delivered;
} iamf_element_stream_t;

// =============================================================================
// Private Functions
// =============================================================================

static int _es_type_is_audio_frame(iamf_obu_type_t type) {
  return type >= ck_iamf_obu_audio_frame &&
         type <= ck_iamf_obu_audio_frame_id17;
}

/** Find the state of a previously acquired element; NULL if none yet. */
static iamf_es_element_t *_es_find(iamf_element_stream_t *self,
                                   uint32_t element_id) {
  uint32_t i = 0;
  for (i = 0; i < self->element_count; ++i)
    if (self->elements[i].element_id == element_id) return &self->elements[i];
  return 0;
}

/** Acquire a fresh state slot for one element; NULL when the table is full. */
static iamf_es_element_t *_es_acquire(iamf_element_stream_t *self,
                                      uint32_t element_id,
                                      IAMF_ElementDataType type) {
  iamf_es_element_t *el = 0;

  if (self->element_count >= IAMF_ES_MAX_ELEMENTS) {
    error("Too many elements in one session (max %d).", IAMF_ES_MAX_ELEMENTS);
    return 0;
  }

  el = &self->elements[self->element_count++];
  memset(el, 0, sizeof(*el));
  el->element_id = element_id;
  el->type = type;
  return el;
}

/* Release every stashed Audio Frame OBU of the current access unit. */
static void _es_obus_release(iamf_es_element_t *el) {
  uint32_t i = 0;
  for (i = 0; i < IAMF_MAX_ELEMENT_SUBSTREAMS; ++i) {
    if (el->obus[i]) {
      iamf_audio_frame_obu_free(el->obus[i]);
      el->obus[i] = 0;
    }
  }
  el->obu_count = 0;
}

/**
 * Establish one element state. Called when the Audio Element OBU arrives or
 * when the first Audio Frame OBU of that element is seen (lazy). Does nothing
 * (and reports no error) while the element has not been collected from the
 * bitstream yet. Failures are recorded in el->failed and kill ONLY this
 * element: the session and the other elements keep working.
 */
static void _es_target_init(iamf_element_stream_t *self,
                            iamf_es_element_t *el) {
  iamf_audio_element_obu_t *aeo = 0;
  iamf_codec_config_obu_t *cco = 0;
  audio_element_t *ae = 0;
  const scene_based_audio_element_obu_t *sbo = 0;
  uint32_t i = 0, count = 0;

  if (el->target_init || el->failed) return;

  ae = iamf_database_get_audio_element(&self->database, el->element_id);
  if (!ae || !ae->audio_element_obu) return; /* not collected yet */

  aeo = ae->audio_element_obu;
  if (aeo->audio_element_type != ck_audio_element_type_scene_based) {
    error("Element %u is not scene-based. Not supported yet.", el->element_id);
    el->failed = IAMF_ERR_UNIMPLEMENTED;
    return;
  }

  cco =
      iamf_database_get_codec_config_obu(&self->database, aeo->codec_config_id);
  if (!cco) {
    error("Codec config %u of element %u is missing.", aeo->codec_config_id,
          el->element_id);
    el->failed = IAMF_ERR_INTERNAL;
    return;
  }

  sbo = def_scene_based_audio_element_obu_ptr(aeo);
  count = array_size(aeo->audio_substream_ids);
  if (count > IAMF_MAX_ELEMENT_SUBSTREAMS) {
    error("Element %u has too many substreams (%u).", el->element_id, count);
    el->failed = IAMF_ERR_INTERNAL;
    return;
  }

  if (el->type == IAMF_ELEMENT_DATA_PCM) {
    el->rec = iamf_element_reconstructor_create();
    if (!el->rec ||
        iamf_element_reconstructor_add_element(el->rec, aeo, cco) != IAMF_OK) {
      error("Failed to make the reconstructor of element %u.", el->element_id);
      if (el->rec) iamf_element_reconstructor_destroy(el->rec);
      el->rec = 0;
      el->failed = IAMF_ERR_INTERNAL;
      return;
    }
  }

  for (i = 0; i < count; ++i)
    el->sub_ids[i] = def_value_wrap_u32(array_at(aeo->audio_substream_ids, i));
  el->sub_count = count;

  el->num_channels = sbo->output_channel_count;
  el->sample_rate =
      ae->codec_config ? ae->codec_config->codec_param.sample_rate : 0;
  el->target_init = 1;

  info(
      "element stream targets element %u: %u channels, %u substreams, "
      "sample rate %u.",
      el->element_id, el->num_channels, el->sub_count, el->sample_rate);
}

/* Deliver one decoded block of the current element as int16 interleaved
 * PCM: the session applies the trimming (zero copy when none), interleaves
 * and quantizes (iamf_audio_block_copy_data, the same convention as the
 * decoder output). A fully trimmed frame is not delivered at all. */
static void _es_deliver_pcm(iamf_element_stream_t *self, iamf_es_element_t *el,
                            iamf_audio_block_t *ablock) {
  iamf_element_stream_data_t *out = self->out;
  iamf_audio_block_t view;
  const float *planar = 0;
  uint32_t ch = 0, nspc = ablock->num_samples_per_channel, valid = 0, need = 0;

  /* The block data is contiguous planar: ch0 | ch1 | ..., each
     num_samples_per_channel long (as written by the core decoders). */
  if (ablock->num_channels > IAMF_MAX_ELEMENT_SUBSTREAMS ||
      nspc < ablock->skip + ablock->padding) {
    error("Bad element block (channels %u, samples %u).", ablock->num_channels,
          nspc);
    iamf_audio_block_delete(ablock);
    return;
  }

  valid = nspc - ablock->skip - ablock->padding;
  if (!valid) { /* fully trimmed frame (e.g. codec priming) */
    iamf_audio_block_delete(ablock);
    return;
  }

  /* Trim application: use the block directly when there is nothing to
     trim, compact the valid region otherwise. */
  if (ablock->skip || ablock->padding) {
    need = ablock->num_channels * valid;
    if (need > el->planar_cap) {
      float *grown = (float *)realloc(el->planar_buf, need * sizeof(float));
      if (!grown) {
        error("Out of memory for %u floats.", need);
        iamf_audio_block_delete(ablock);
        return;
      }
      el->planar_buf = grown;
      el->planar_cap = need;
    }
    for (ch = 0; ch < ablock->num_channels; ++ch)
      memcpy(el->planar_buf + ch * valid,
             ablock->data + ch * nspc + ablock->skip, valid * sizeof(float));
    planar = el->planar_buf;
  } else
    planar = ablock->data;

  need = ablock->num_channels * valid;
  if (need > el->pcm_out_cap) {
    int16_t *grown = (int16_t *)realloc(el->pcm_out, need * sizeof(int16_t));
    if (!grown) {
      error("Out of memory for %u int16 samples.", need);
      iamf_audio_block_delete(ablock);
      return;
    }
    el->pcm_out = grown;
    el->pcm_out_cap = need;
  }

  memset(&view, 0, sizeof(view));
  view.data = (float *)planar;
  view.num_channels = ablock->num_channels;
  view.num_samples_per_channel = valid;
  if (iamf_audio_block_copy_data(&view, (uint8_t *)el->pcm_out,
                                 ck_sample_format_i16_interleaved)) {
    error("The int16 conversion of element %u failed.", el->element_id);
    iamf_audio_block_delete(ablock);
    return;
  }

  if (el->pcm_block) iamf_audio_block_delete(el->pcm_block);
  el->pcm_block = ablock;
  self->delivered = 1;

  if (!out) return;
  memset(out, 0, sizeof(*out));
  out->element_id = el->element_id;
  out->type = IAMF_ELEMENT_DATA_PCM;
  out->pcm.sample_rate = el->sample_rate;
  out->pcm.num_channels = ablock->num_channels;
  out->pcm.num_samples = valid;
  out->pcm.interleaved = el->pcm_out;
}

static void _es_deliver_obus(iamf_element_stream_t *self,
                             iamf_es_element_t *el) {
  iamf_element_stream_data_t *out = self->out;
  uint32_t i = 0;

  self->delivered = 1;
  if (!out) return;
  memset(out, 0, sizeof(*out));
  out->element_id = el->element_id;
  out->type = IAMF_ELEMENT_DATA_AUDIO_FRAME_OBU;
  out->obu.num_frames = el->sub_count;
  for (i = 0; i < el->sub_count; ++i) {
    iamf_audio_frame_obu_t *afo = el->obus[i];
    iamf_element_obu_frame_t *frame = &out->obu.frames[i];
    frame->substream_id = el->sub_ids[i];
    frame->data = afo->audio_frame->data;
    frame->size = afo->audio_frame->size;
    frame->trim_start = afo->num_samples_to_trim_at_start;
    frame->trim_end = afo->num_samples_to_trim_at_end;
  }
  /* The stashed OBUs stay alive until the next access unit of THIS element
     is collected. */
}

/** Route one Audio Frame OBU of the current element's access unit. Frames of
 *  the other elements are dropped here: they do not touch this element's
 *  reconstructor or stash, so their decode state stays intact. */
static iamf_parser_state_t _es_process_frame_obu(iamf_element_stream_t *self,
                                                 iamf_audio_frame_obu_t *afo) {
  iamf_es_element_t *el = self->current;

  if (!el) { /* Defensive: no element in this process() call. */
    iamf_audio_frame_obu_free(afo);
    return ck_iamf_parser_state_run;
  }
  if (el->failed) { /* This element is dead: drop the frame silently. */
    iamf_audio_frame_obu_free(afo);
    return ck_iamf_parser_state_run;
  }
  if (!el->target_init) {
    _es_target_init(self, el);
    if (el->failed) {
      iamf_audio_frame_obu_free(afo);
      return ck_iamf_parser_state_stop;
    }
    if (!el->target_init) {
      /* Descriptors of the requested element are not in the stream yet. */
      iamf_audio_frame_obu_free(afo);
      return ck_iamf_parser_state_run;
    }
  }

  if (el->type == IAMF_ELEMENT_DATA_PCM) {
    int ret = iamf_element_reconstructor_add_audio_frame_obu(el->rec, afo);
    if (ret == 1) {
      /* All substreams of the target element are ready: decode one frame. */
      iamf_audio_block_t *ablock = iamf_element_reconstructor_process(el->rec);
      if (!ablock) return ck_iamf_parser_state_run;
      _es_deliver_pcm(self, el, ablock);
      if (!self->delivered)
        return ck_iamf_parser_state_run; /* fully trimmed: not delivered */
      return ck_iamf_parser_state_stop;
    }
    /* ret <= 0: a frame of another element (already freed by the
       reconstructor), or waiting for the remaining substreams. */
    return ck_iamf_parser_state_run;
  }

  /* OBU data form: collect the substream frames of one access unit. */
  {
    int slot = -1;
    uint32_t i = 0;
    for (i = 0; i < el->sub_count; ++i) {
      if (el->sub_ids[i] == afo->audio_substream_id) {
        slot = (int)i;
        break;
      }
    }
    if (slot < 0) { /* Not a substream of the target element. */
      iamf_audio_frame_obu_free(afo);
      return ck_iamf_parser_state_run;
    }
    if (el->obu_count == 0 || el->obus[slot]) {
      /* A new access unit starts, or the previous one was incomplete
         (duplicate substream): drop what was collected so far. */
      _es_obus_release(el);
    }
    el->obu_count++;
    el->obus[slot] = afo;
    if (el->obu_count == el->sub_count) {
      _es_deliver_obus(self, el);
      return ck_iamf_parser_state_stop;
    }
    return ck_iamf_parser_state_run;
  }
}

/**
 * OBU parser callback. The session phase decides the meaning of each OBU:
 *  - configure phase: descriptor OBUs are collected into the database, the
 *    first Audio Frame OBU ends the phase (switch: not consumed);
 *  - extraction phase: Audio Frame OBUs are routed to the current element
 *    (self->current, set by IAMF_element_stream_process), descriptor OBUs
 *    are skipped (they belong to configure).
 */
static iamf_parser_state_t _es_obu_process(iamf_obu_t *obu, void *user_data) {
  iamf_element_stream_t *self = (iamf_element_stream_t *)user_data;

  if (!obu) return ck_iamf_parser_state_run;
  if (iamf_obu_is_redundant_copy(obu)) {
    iamf_obu_free(obu);
    return ck_iamf_parser_state_run;
  }

  if (_es_type_is_audio_frame(obu->obu_type)) {
    if (self->mode == ck_es_mode_configure) {
      /* Descriptor phase ends here. The parser 'switch' state makes this
         OBU NOT consumed, so the extraction phase can re-read it. */
      debug("descriptor phase finished at the first frame OBU.");
      iamf_obu_free(obu);
      return ck_iamf_parser_state_switch;
    }
    return _es_process_frame_obu(self, def_audio_frame_obu_ptr(obu));
  }

  switch (obu->obu_type) {
    case ck_iamf_obu_sequence_header:
    case ck_iamf_obu_codec_config:
    case ck_iamf_obu_audio_element:
      if (self->mode == ck_es_mode_process) {
        warn("Skip descriptor OBU %s in the extraction phase.",
             iamf_obu_type_string(obu->obu_type));
        iamf_obu_free(obu);
        break;
      }
      if (iamf_database_add_obu(&self->database, obu) != IAMF_OK) {
        iamf_obu_free(obu);
        break;
      }
      /* The target is NOT established here: in the configure phase the
         requested element id / data type are not known yet. It is
         established lazily by the first frame OBU of the extraction
         phase (_es_process_frame_obu). */
      break;
    default:
      /* Mix Presentation / Parameter Block / Metadata / Temporal Delimiter:
         an element centric session has no use for them. */
      iamf_obu_free(obu);
      break;
  }

  return ck_iamf_parser_state_run;
}

// =============================================================================
// Public APIs
// =============================================================================

IAMF_ElementStreamHandle IAMF_element_stream_open(void) {
  iamf_element_stream_t *self = 0;
  iamf_obu_extra_parameters_t eparam;

  info("open element stream.");
  self = def_mallocz(iamf_element_stream_t, 1);
  if (!self) {
    error("Failed to allocate the element stream.");
    return 0;
  }

  /* Parameter block OBUs may appear in the stream; give the parser the
     database backed interfaces so they are parsed (and dropped) safely. */
  memset(&eparam, 0, sizeof(eparam));
  eparam.pbo_interfaces.this = &self->database;
  eparam.pbo_interfaces.get_parameter_base =
      (fun_get_parameter_base_t)iamf_database_get_parameter_base;
  eparam.pbo_interfaces.get_recon_gain_present_flags =
      (fun_get_recon_gain_present_flags_t)
          iamf_database_get_recon_gain_present_flags;

  if (iamf_database_init(&self->database) != IAMF_OK ||
      iamf_database_set_profile(&self->database, def_iamf_profile_default) !=
          IAMF_OK) {
    error("Failed to initialize the database.");
    iamf_database_uninit(&self->database);
    def_free(self);
    return 0;
  }

  self->parser = iamf_obu_parser_create(_es_obu_process, self, &eparam);
  if (!self->parser) {
    error("Failed to create the OBU parser.");
    iamf_database_uninit(&self->database);
    def_free(self);
    return 0;
  }

  return (IAMF_ElementStreamHandle)self;
}

int IAMF_element_stream_close(IAMF_ElementStreamHandle handle) {
  iamf_element_stream_t *self = (iamf_element_stream_t *)handle;
  uint32_t i = 0;

  if (!self) return IAMF_ERR_BAD_ARG;

  if (self->parser) iamf_obu_parser_destroy(self->parser);
  for (i = 0; i < self->element_count; ++i) {
    iamf_es_element_t *el = &self->elements[i];
    if (el->rec) iamf_element_reconstructor_destroy(el->rec);
    _es_obus_release(el);
    if (el->pcm_block) iamf_audio_block_delete(el->pcm_block);
    def_free(el->planar_buf);
    def_free(el->pcm_out);
  }
  iamf_database_uninit(&self->database);
  def_free(self);

  info("close element stream.");
  return IAMF_OK;
}

int IAMF_element_stream_get_elements(IAMF_ElementStreamHandle handle,
                                     iamf_audio_element_info_t *infos,
                                     uint32_t *count) {
  iamf_element_stream_t *self = (iamf_element_stream_t *)handle;
  uint32_t n = 0, i = 0, cap = 0;

  if (!self || !count) return IAMF_ERR_BAD_ARG;

  n = (uint32_t)vector_size(self->database.audio_elements);
  if (!infos) {
    *count = n;
    return n ? IAMF_OK : IAMF_ERR_PENDING;
  }

  cap = *count;
  *count = n;
  if (!n) return IAMF_ERR_PENDING;

  for (i = 0; i < n && i < cap; ++i) {
    audio_element_t *ae = def_value_wrap_type_ptr(
        audio_element_t, vector_at(self->database.audio_elements, i));
    iamf_audio_element_info_t *info = &infos[i];
    iamf_audio_element_obu_t *aeo = ae ? ae->audio_element_obu : 0;

    memset(info, 0, sizeof(*info));
    if (!aeo) continue;

    info->element_id = ae->id;
    info->element_type = (IAMF_AudioElementType)aeo->audio_element_type;
    info->codec_id =
        ae->codec_config
            ? def_iamf_codec_id_cast(ae->codec_config->codec_param.type)
            : IAMF_CODEC_UNKNOWN;
    info->channel_layout = IA_CHANNEL_LAYOUT_NONE;

    switch (aeo->audio_element_type) {
      case ck_audio_element_type_scene_based:
        info->num_channels =
            def_scene_based_audio_element_obu_ptr(aeo)->output_channel_count;
        break;
      case ck_audio_element_type_channel_based: {
        /* Same accumulation as the decoder stream info fallback. */
        channel_based_audio_element_obu_t *cbo =
            def_channel_based_audio_element_obu_ptr(aeo);
        uint32_t channels = 0, layer = 0;
        for (layer = 0; layer < cbo->max_valid_layers; ++layer) {
          obu_channel_layer_config_t *config = def_value_wrap_optional_ptr(
              array_at(cbo->channel_audio_layer_configs, layer));
          if (config)
            channels +=
                config->substream_count + config->coupled_substream_count;
        }
        info->num_channels = channels;
        break;
      }
      case ck_audio_element_type_object_based:
        info->num_channels =
            def_object_based_audio_element_obu_ptr(aeo)->num_objects;
        break;
      default:
        break;
    }
  }

  return IAMF_OK;
}

int IAMF_element_stream_configure(IAMF_ElementStreamHandle handle,
                                  const uint8_t *data, uint32_t size,
                                  uint32_t *rsize) {
  iamf_element_stream_t *self = (iamf_element_stream_t *)handle;
  uint32_t consumed = 0;

  if (rsize) *rsize = 0;
  if (!self || !data || !size) return IAMF_ERR_BAD_ARG;

  self->mode = ck_es_mode_configure;
  consumed = iamf_obu_parser_parse(self->parser, data, size);
  if (rsize) *rsize = consumed;

  if (iamf_obu_parser_get_state(self->parser) == ck_iamf_parser_state_switch)
    return 1; /* met the first frame OBU: descriptor phase finished */

  if (!consumed) return IAMF_ERR_BUFFER_TOO_SMALL;

  return IAMF_OK;
}

int IAMF_element_stream_process(IAMF_ElementStreamHandle handle,
                                uint32_t element_id, IAMF_ElementDataType type,
                                const uint8_t *data, uint32_t size,
                                uint32_t *rsize,
                                iamf_element_stream_data_t *out) {
  iamf_element_stream_t *self = (iamf_element_stream_t *)handle;
  iamf_es_element_t *el = 0;
  uint32_t consumed = 0;

  if (rsize) *rsize = 0;
  if (!self) return IAMF_ERR_BAD_ARG;

  /* The extraction phase needs the descriptors collected by configure. */
  if (vector_size(self->database.audio_elements) == 0) {
    error(
        "No audio element collected. Call IAMF_element_stream_configure "
        "first.");
    return IAMF_ERR_INVALID_STATE;
  }

  /* Per-element state lookup: reuse the slot of a previous call, or create
     one for a new element id. Different element ids may be used from call to
     call: their states (substreams, access units, reconstructors, delivered
     blocks) are fully independent. */
  el = _es_find(self, element_id);
  if (el) {
    if (el->target_init && el->type != type) {
      /* The data form is locked per element once the target is established
         (the same rule as the old single element session). */
      error(
          "Element %u was already being extracted as type %d (requested "
          "%d). Reopen the session to switch.",
          element_id, (int)el->type, (int)type);
      return IAMF_ERR_INVALID_STATE;
    }
    el->type = type; /* before target_init the type may still be re-chosen */
    if (el->failed) return el->failed;
  } else {
    /* Not extracted before: it must be one of the collected elements. */
    if (!iamf_database_get_audio_element(&self->database, element_id)) {
      error("Element %u is not in this stream.", element_id);
      return IAMF_ERR_BAD_ARG;
    }
    el = _es_acquire(self, element_id, type);
    if (!el) return IAMF_ERR_ALLOC_FAIL;
  }

  /* Flush: deliver what the codec delay still holds (PCM data form only).
     It flushes the element named by element_id, not the whole session. */
  if (!data || !size) {
    iamf_audio_block_t *ablock = 0;
    if (!el->target_init || el->type != IAMF_ELEMENT_DATA_PCM)
      return IAMF_ERR_BAD_ARG;
    self->current = el;
    self->out = out;
    self->delivered = 0;
    ablock = iamf_element_reconstructor_flush(el->rec, element_id);
    if (!ablock) return IAMF_ERR_PENDING;
    _es_deliver_pcm(self, el, ablock);
    return IAMF_OK;
  }

  if (!out) return IAMF_ERR_BAD_ARG;

  self->mode = ck_es_mode_process;
  self->current = el;
  self->out = out;
  self->delivered = 0;

  consumed = iamf_obu_parser_parse(self->parser, data, size);
  if (rsize) *rsize = consumed;

  if (el->failed) return el->failed;
  if (self->delivered) return IAMF_OK;
  if (!consumed) return IAMF_ERR_BUFFER_TOO_SMALL;

  return IAMF_ERR_PENDING;
}
