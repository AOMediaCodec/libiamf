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
 * @file test_iamfes.c
 * @brief IAMF element stream extraction tool (iamfes).
 *
 * Extracts the PCM or the Audio Frame OBUs of one or more scene-based
 * (Ambisonics) Audio Elements from an IAMF bitstream. Both containers are
 * supported:
 *   - raw OBU bitstream (.iamf): the descriptor region is separated by
 *     @ref IAMF_element_stream_configure itself (it stops at the first
 *     Audio Frame OBU and reports the consumed bytes);
 *   - MP4 (.mp4): the demux reuses the iamfdec components
 *     (MP4IAMFParser: descriptor OBUs from the sample entry + one access
 *     unit per read_packet call).
 *
 * usage:
 *   iamfes <input(.iamf|.mp4)> list
 *       Query the stream: print the information of every Audio Element
 *       (id, type, codec, channels) and exit. No extraction is done.
 *   iamfes <input(.iamf|.mp4)> <pcm|obu> <output> [element_ids]
 *       Extract one or more elements in ONE session (multiple calls of
 *       IAMF_element_stream_process with different element ids).
 *       element_ids is optional: a single id, a comma separated list
 *       (id1,id2,...) or "all" (every scene-based element). Without it
 *       the first scene-based element found in the stream is used.
 *       With one element the output file is exactly <output>; with
 *       several elements the output of each element goes to
 *       <output>_elem<id>. An element that reports a fatal error (e.g. a
 *       channel-based element) is skipped; the other elements keep being
 *       extracted. Output of "pcm" is an int16 interleaved WAV file (the
 *       session delivers WAV-ready samples, no conversion is done here).
 *       Output of "obu" is the concatenation of the Audio Frame OBU
 *       payloads.
 * @version 0.3
 * @date Created 12/25/2025
 **/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "IAMF_element_stream.h"
#include "dep_wavwriter.h" /* iamfdec external: WAV output */
#include "iamf_header.h"   /* iamfdec: descriptor OBUs from MP4 */
#include "mp4iamfpar.h"    /* iamfdec: MP4 demux */

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

static const char *element_type_string(IAMF_AudioElementType type) {
  switch (type) {
    case AUDIO_ELEMENT_CHANNEL_BASED:
      return "channel-based";
    case AUDIO_ELEMENT_SCENE_BASED:
      return "scene-based";
    case AUDIO_ELEMENT_OBJECT_BASED:
      return "object-based";
    default:
      return "unknown";
  }
}

/* Output context: OBU payloads go to a plain file; PCM goes to an
 * interleaved WAV file. The WAV is opened lazily: the first delivered
 * element frame reveals the sample rate and the channel count for its
 * header. The session already delivers int16 interleaved samples (trim
 * applied), so this side only writes them. */
typedef struct {
  const char *path;
  FILE *fp;  /* OBU data form */
  void *wav; /* PCM data form */
} output_t;

/** Upper bound of elements extractable by one tool run (library allows
 *  IAMF_ES_MAX_ELEMENTS = the maximum element count of an IAMF stream). */
#define MAX_EXTRACT_ELEMENTS 28

/** One extraction target: element id, its error state and its output. */
typedef struct {
  uint32_t element_id;
  int dead;            /* Set when the element reported a fatal error. */
  uint64_t frames;     /* Element frames delivered by the session. */
  uint64_t written;    /* Written samples (pcm) or access units (obu). */
  uint64_t stream_pos; /* Raw driver: this target's own file offset in the
                          shared sliding window (the parser keeps no input
                          state, so every target parses from its own pos). */
  char path[512];      /* Output path of this element (out.path points here). */
  output_t out;
} extract_target_t;

/* With several elements the output of each element goes to
   "<output>_elem<id>"; with a single element the path is used as-is. */
static void build_output_path(char *dst, size_t cap, const char *base,
                              uint32_t element_id, uint32_t count) {
  if (count <= 1)
    snprintf(dst, (int)cap, "%s", base);
  else
    snprintf(dst, (int)cap, "%s_elem%u", base, element_id);
}

/* Parse a comma separated element id list ("10,11") into targets. */
static int parse_element_ids(const char *arg, extract_target_t *targets,
                             uint32_t *count) {
  const char *p = arg;
  uint32_t n = 0;

  while (*p && n < MAX_EXTRACT_ELEMENTS) {
    char *end = 0;
    unsigned long id = strtoul(p, &end, 10);
    if (end == p || id > 0xffffffffUL) {
      fprintf(stderr, "invalid element id list '%s'\n", arg);
      return -1;
    }
    targets[n].element_id = (uint32_t)id;
    ++n;
    p = end;
    if (*p == ',')
      ++p;
    else if (*p) {
      fprintf(stderr, "invalid element id list '%s'\n", arg);
      return -1;
    }
  }
  if (!n) {
    fprintf(stderr, "invalid element id list '%s'\n", arg);
    return -1;
  }
  *count = n;
  return 0;
}

/* The session delivers int16 interleaved samples with the trimming already
 * applied: just write them. */
static int write_pcm_frame(output_t *out,
                           const iamf_element_stream_data_t *frame,
                           uint64_t *samples) {
  uint32_t bytes = 0;

  if (!frame->pcm.num_samples) return 0; /* nothing valid: skip */

  if (!out->wav) {
    out->wav = dep_wav_write_open2(out->path, DEP_WAVE_FORMAT_PCM,
                                   (int)frame->pcm.sample_rate, 16,
                                   (int)frame->pcm.num_channels);
    if (!out->wav) {
      fprintf(stderr, "cannot create WAV %s\n", out->path);
      return -1;
    }
  }

  bytes = frame->pcm.num_samples * frame->pcm.num_channels * sizeof(int16_t);
  dep_wav_write_data(out->wav, (const unsigned char *)frame->pcm.interleaved,
                     (int)bytes);
  *samples += frame->pcm.num_samples;
  return 0;
}

static int write_frame(output_t *out, iamf_element_stream_data_t *frame,
                       IAMF_ElementDataType type, uint64_t *written) {
  if (type == IAMF_ELEMENT_DATA_PCM)
    return write_pcm_frame(out, frame, written);
  {
    uint32_t i = 0;
    for (i = 0; i < frame->obu.num_frames; ++i) {
      if (fwrite(frame->obu.frames[i].data, 1, frame->obu.frames[i].size,
                 out->fp) != frame->obu.frames[i].size)
        return -1;
    }
    ++(*written); /* one access unit */
  }
  return 0;
}

static void output_close(output_t *out) {
  if (out->wav) dep_wav_write_close(out->wav);
  if (out->fp) fclose(out->fp);
  memset(out, 0, sizeof(*out));
}

/* Feed one fragment to the session until an element frame is delivered or
 * the fragment is exhausted. A fatal error of THIS element marks it dead
 * and stops feeding it; the session and the other targets keep working.
 * Returns 0 on success, -1 on error. */
static int feed_fragment(IAMF_ElementStreamHandle es, extract_target_t *t,
                         IAMF_ElementDataType type, const uint8_t *data,
                         uint32_t size) {
  iamf_element_stream_data_t frame;
  uint32_t pos = 0;
  while (pos < size) {
    uint32_t rs = 0;
    int ret = IAMF_element_stream_process(es, t->element_id, type, data + pos,
                                          size - pos, &rs, &frame);
    pos += rs;
    if (ret == IAMF_OK) {
      ++t->frames;
      if (write_frame(&t->out, &frame, type, &t->written)) {
        fprintf(stderr, "writing output of element %u failed\n", t->element_id);
        return -1;
      }
    } else if (ret == IAMF_ERR_PENDING) {
      if (!rs) {
        fprintf(stderr, "truncated bitstream at %u\n", pos);
        return -1;
      }
    } else {
      fprintf(stderr, "element %u: process failed: %d (skipping)\n",
              t->element_id, ret);
      t->dead = 1;
      return 0;
    }
  }
  return 0;
}

/* Query the collected elements and print them (the "list" command body). */
static int print_elements(IAMF_ElementStreamHandle es,
                          iamf_audio_element_info_t *elements,
                          uint32_t *count) {
  uint32_t i = 0;
  int ret = IAMF_element_stream_get_elements(es, elements, count);
  if (ret != IAMF_OK) {
    fprintf(stderr, "no audio element collected\n");
    return -1;
  }
  printf("%u audio element(s):\n", *count);
  for (i = 0; i < *count && i < MAX_EXTRACT_ELEMENTS; ++i)
    printf("  element %u: %s, codec %d, channels %u\n", elements[i].element_id,
           element_type_string(elements[i].element_type),
           (int)elements[i].codec_id, elements[i].num_channels);
  return 0;
}

/* Enumerate the collected elements (print them) and resolve the extraction
 * targets: the user provided ids ("10,11" / "all") or, without any argument,
 * the first scene-based element. */
static int resolve_targets(IAMF_ElementStreamHandle es, const char *ids_arg,
                           extract_target_t *targets, uint32_t *count,
                           iamf_audio_element_info_t *elements) {
  uint32_t n = MAX_EXTRACT_ELEMENTS, i = 0, picked = 0;
  int all = 0;

  if (IAMF_element_stream_get_elements(es, elements, &n) != IAMF_OK || !n) {
    fprintf(stderr, "no audio element collected\n");
    return -1;
  }
  printf("%u audio element(s):\n", n);
  for (i = 0; i < n && i < MAX_EXTRACT_ELEMENTS; ++i)
    printf("  element %u: %s, codec %d, channels %u\n", elements[i].element_id,
           element_type_string(elements[i].element_type),
           (int)elements[i].codec_id, elements[i].num_channels);

  /* explicit id list */
  if (ids_arg && strcmp(ids_arg, "all")) {
    if (parse_element_ids(ids_arg, targets, count)) return -1;
    for (i = 0; i < *count; ++i) {
      uint32_t j = 0, found = 0;
      for (j = 0; j < n && j < MAX_EXTRACT_ELEMENTS; ++j)
        if (elements[j].element_id == targets[i].element_id) {
          found = 1;
          break;
        }
      if (!found) {
        fprintf(stderr, "element %u is not in this stream\n",
                targets[i].element_id);
        return -1;
      }
    }
    return 0;
  }

  /* no ids: "all" takes every scene-based element, none takes the first */
  all = ids_arg && !strcmp(ids_arg, "all");
  for (i = 0; i < n && i < MAX_EXTRACT_ELEMENTS; ++i) {
    if (elements[i].element_type != AUDIO_ELEMENT_SCENE_BASED) continue;
    targets[picked++].element_id = elements[i].element_id;
    if (!all) {
      printf("auto-selected scene-based element %u\n", elements[i].element_id);
      break;
    }
  }
  if (!picked) {
    fprintf(stderr, "no scene-based element found\n");
    return -1;
  }
  *count = picked;
  return 0;
}

/* Open the output of every target: OBU outputs are plain files opened now,
   PCM outputs are WAV files opened lazily by the first delivered frame. */
static int open_outputs(extract_target_t *targets, uint32_t count,
                        IAMF_ElementDataType type, const char *out_path) {
  uint32_t i = 0;

  for (i = 0; i < count; ++i) {
    extract_target_t *t = &targets[i];
    build_output_path(t->path, sizeof(t->path), out_path, t->element_id, count);
    t->out.path = t->path;
    if (type == IAMF_ELEMENT_DATA_AUDIO_FRAME_OBU) {
      t->out.fp = fopen(t->path, "wb");
      if (!t->out.fp) {
        fprintf(stderr, "cannot open %s for writing\n", t->path);
        return -1;
      }
    }
  }
  return 0;
}

/* ------------------------------------------------------------------ */
/* raw stream: streaming drivers (no whole-file buffer)                 */
/* ------------------------------------------------------------------ */

/** Read chunk size of the streaming raw drivers. A single OBU bigger than
 *  one chunk makes the buffer grow on demand (bounded below). */
#define STREAM_CHUNK 65536
/** Upper bound of the streaming buffer: one OBU may never exceed this. */
#define STREAM_BUF_MAX (16u << 20)

/* Grow the streaming buffer (double it, up to STREAM_BUF_MAX). Returns 0
 * on success (*buf/*cap updated), -1 on failure (reason printed). */
static int stream_buf_grow(uint8_t **buf, uint32_t *cap) {
  uint8_t *grown = 0;
  if (*cap >= STREAM_BUF_MAX) {
    fprintf(stderr, "a single OBU exceeds %u bytes\n", STREAM_BUF_MAX);
    return -1;
  }
  *cap *= 2;
  grown = (uint8_t *)realloc(*buf, *cap);
  if (!grown) {
    fprintf(stderr, "out of memory for %u bytes\n", *cap);
    return -1;
  }
  *buf = grown;
  return 0;
}

/* Configure the session from a raw stream FILE without loading it whole:
 * read chunks and feed them until the first frame OBU (the parser does
 * not consume it, see IAMF_element_stream_configure). The unconsumed tail
 * of a chunk (a partial OBU) stays at the buffer front and is re-fed
 * together with the next chunk. *frame_start receives the file offset
 * where the frame data begins. When the file ends before any frame OBU,
 * allow_eof (the "list" query) accepts it and reports the file end;
 * otherwise (extraction needs frames) it is an error. Returns 0 on
 * success, -1 on error. */
static int stream_configure(IAMF_ElementStreamHandle es, FILE *f,
                            uint32_t *frame_start, int allow_eof) {
  uint8_t *buf = 0;
  uint32_t cap = STREAM_CHUNK, have = 0, consumed_total = 0, eof = 0;
  int ret = -1;

  buf = (uint8_t *)malloc(cap);
  if (!buf) {
    fprintf(stderr, "out of memory for the streaming buffer\n");
    return -1;
  }

  while (1) {
    size_t got = 0;
    if (!eof) {
      if (have == cap && stream_buf_grow(&buf, &cap)) goto done;
      got = fread(buf + have, 1, cap - have, f);
      have += (uint32_t)got;
      if (!got) eof = 1;
    }
    if (!have) { /* end of the file without any frame OBU */
      if (allow_eof) {
        *frame_start = consumed_total;
        ret = 0;
      } else
        fprintf(stderr, "configure: no frame OBU found\n");
      goto done;
    }
    {
      uint32_t rs = 0;
      int r = IAMF_element_stream_configure(es, buf, have, &rs);
      consumed_total += rs;
      if (r == 1) {
        /* The descriptor region ends here; the frame OBU was NOT consumed,
           so the frame data begins at the consumed offset. */
        *frame_start = consumed_total;
        ret = 0;
        goto done;
      }
      if (r == IAMF_OK || r == IAMF_ERR_BUFFER_TOO_SMALL) {
        if (!rs && eof) {
          fprintf(stderr, "configure: truncated descriptor region\n");
          goto done;
        }
        /* Keep the unconsumed tail, read more data behind it. */
        memmove(buf, buf + rs, have - rs);
        have -= rs;
        continue;
      }
      fprintf(stderr, "configure failed: %d\n", r);
      goto done;
    }
  }
done:
  free(buf);
  return ret;
}

/* Feed the raw stream FILE to EVERY target through ONE shared sliding
 * window (single pass over the file): all targets take turns consuming
 * the window from their own offsets, the window may only slide past the
 * bytes every active target has consumed (the slowest target bounds the
 * window), and new data is read behind the window tail. The parser keeps
 * no input state, so each target re-parses the shared bytes from its own
 * position. The file is opened once and read exactly once, while the
 * memory stays bounded (window = slowest target lag + one chunk).
 * Returns 0 on success, -1 on error. */
static int feed_targets_window(IAMF_ElementStreamHandle es,
                               extract_target_t *targets, uint32_t count,
                               IAMF_ElementDataType type, FILE *f,
                               uint32_t start) {
  uint8_t *buf = 0;
  uint32_t cap = STREAM_CHUNK, i = 0;
  uint64_t lo = start, hi = start;
  int eof = 0, failed = 0, done = 0;

  buf = (uint8_t *)malloc(cap);
  if (!buf) {
    fprintf(stderr, "out of memory for the streaming buffer\n");
    return -1;
  }
  if (fseek(f, (long)start, SEEK_SET)) {
    fprintf(stderr, "cannot seek to %u\n", start);
    free(buf);
    return -1;
  }
  for (i = 0; i < count; ++i) targets[i].stream_pos = start;

  while (!done && !failed) {
    uint64_t min_pos = hi;
    uint32_t active = 0;

    /* every target consumes the window from its own offset */
    for (i = 0; i < count && !failed; ++i) {
      extract_target_t *t = &targets[i];
      if (t->dead) continue;
      ++active;
      while (t->stream_pos < hi) {
        iamf_element_stream_data_t frame;
        uint32_t rs = 0;
        int r = IAMF_element_stream_process(
            es, t->element_id, type, buf + (uint32_t)(t->stream_pos - lo),
            (uint32_t)(hi - t->stream_pos), &rs, &frame);
        t->stream_pos += rs;
        if (r == IAMF_OK) {
          ++t->frames;
          if (write_frame(&t->out, &frame, type, &t->written)) failed = 1;
          continue; /* more frames may be ready in the window */
        }
        if (r == IAMF_ERR_PENDING || r == IAMF_ERR_BUFFER_TOO_SMALL) break;
        fprintf(stderr, "element %u: process failed: %d (skipping)\n",
                t->element_id, r);
        t->dead = 1; /* a dead element is not a run error: keep the others */
        break;
      }
    }
    if (failed) break;

    /* the window may only slide past the slowest active target */
    for (i = 0; i < count; ++i)
      if (!targets[i].dead && targets[i].stream_pos < min_pos)
        min_pos = targets[i].stream_pos;

    if (!active) break; /* every target died: nothing more to feed */

    if (eof) {
      if (min_pos < hi) {
        /* an active target is stuck inside the window and the file has
           no more data: the bitstream is truncated. */
        for (i = 0; i < count; ++i)
          if (!targets[i].dead && targets[i].stream_pos < hi) {
            fprintf(stderr, "element %u: truncated bitstream\n",
                    targets[i].element_id);
            break;
          }
        failed = 1;
      }
      break; /* min_pos == hi: every target consumed the whole file */
    }

    /* slide the window, then read more data behind its tail */
    if (min_pos > lo) {
      memmove(buf, buf + (uint32_t)(min_pos - lo), (uint32_t)(hi - min_pos));
      lo = min_pos;
    }
    if (hi - lo == cap && stream_buf_grow(&buf, &cap)) {
      failed = 1;
      break;
    }
    {
      size_t got =
          fread(buf + (uint32_t)(hi - lo), 1, cap - (uint32_t)(hi - lo), f);
      hi += got;
      if (!got) eof = 1;
    }
  }

  free(buf);
  return failed ? -1 : 0;
}

/* The "list" command: feed the descriptors only, print every Audio Element
 * of the stream and exit. No frame is read, no extraction is done. */
static int do_list(IAMF_ElementStreamHandle es, const char *path, int is_mp4) {
  iamf_audio_element_info_t elements[MAX_EXTRACT_ELEMENTS];
  uint32_t count = MAX_EXTRACT_ELEMENTS;

  if (is_mp4) {
    MP4IAMFParser par;
    IAMFHeader *header = 0;
    uint8_t *desc = 0;
    uint32_t desc_size = 0, rs = 0;
    int ret;

    mp4_iamf_parser_init(&par);
    mp4_iamf_parser_set_logger(&par, 0);
    if (mp4_iamf_parser_open_audio_track(&par, path, &header) < 0) {
      fprintf(stderr, "mp4: no IAMF audio track found\n");
      mp4_iamf_parser_close(&par);
      return -1;
    }
    if (!iamf_header_read_description_OBUs(header, &desc, &desc_size)) {
      fprintf(stderr, "mp4: no descriptor OBUs\n");
      mp4_iamf_parser_close(&par);
      return -1;
    }
    ret = IAMF_element_stream_configure(es, desc, desc_size, &rs);
    free(desc);
    mp4_iamf_parser_close(&par);
    if (ret < 0) {
      fprintf(stderr, "configure failed: %d\n", ret);
      return -1;
    }
  } else {
    FILE *in = 0;
    uint32_t frame_start = 0;
    int ret;

    in = fopen(path, "rb");
    if (!in) {
      fprintf(stderr, "cannot read %s\n", path);
      return -1;
    }
    ret = stream_configure(es, in, &frame_start, 1);
    fclose(in);
    if (ret) return -1; /* the frame region is not read for a query */
  }

  return print_elements(es, elements, &count);
}

/* ------------------------------------------------------------------ */
/* command line and container drivers                                   */
/* ------------------------------------------------------------------ */

/** Everything the extraction drivers need, in one place. */
typedef struct {
  const char *in_path;       /* Input bitstream (.iamf or .mp4). */
  const char *out_path;      /* Output base path. */
  const char *ids_arg;       /* NULL, "all" or "id[,id...]". */
  IAMF_ElementDataType type; /* pcm or obu. */
} es_options_t;

/* Parse the command line. argv[4] is the element ids ("all" or a comma
   separated list) and the last argument. The pcm output is a fixed int16
   interleaved WAV (the session delivers it ready), so there is no sample
   format option any more. Returns 0 on success, -1 after printing the
   usage or the reason. */
static int parse_arguments(int argc, char *argv[], es_options_t *opt,
                           int *is_list) {
  const char *mode = 0;

  memset(opt, 0, sizeof(*opt));
  opt->in_path = argv[1];
  *is_list = 0;

  if (argc == 3 && !strcmp(argv[2], "list")) {
    *is_list = 1;
    return 0;
  }
  if (argc < 4 || argc > 5) {
    fprintf(stderr,
            "usage: %s <input(.iamf|.mp4)> list\n"
            "       %s <input(.iamf|.mp4)> <pcm|obu> <output> "
            "[element_ids|all]\n"
            "       (the pcm output is a fixed int16 interleaved WAV)\n",
            argv[0], argv[0]);
    return -1;
  }

  mode = argv[2];
  opt->out_path = argv[3];
  if (!strcmp(mode, "pcm")) {
    opt->type = IAMF_ELEMENT_DATA_PCM;
  } else if (!strcmp(mode, "obu")) {
    opt->type = IAMF_ELEMENT_DATA_AUDIO_FRAME_OBU;
  } else {
    fprintf(stderr, "unknown mode '%s' (pcm|obu|list)\n", mode);
    return -1;
  }

  opt->ids_arg = argc > 4 ? argv[4] : 0;
  return 0;
}

/* Detect the input container: an MP4 file starts with a 12 byte header
   whose bytes 4..7 are "ftyp". Returns 0 on success (*is_mp4 set), -1 on
   error. */
static int detect_container(const char *path, int *is_mp4) {
  FILE *in = fopen(path, "rb");
  uint8_t head[12] = {0};

  if (!in || fread(head, 1, 12, in) != 12) {
    fprintf(stderr, "cannot read %s\n", path);
    if (in) fclose(in);
    return -1;
  }
  fclose(in);
  *is_mp4 = !memcmp(head + 4, "ftyp", 4);
  return 0;
}

/* Resolve the extraction targets from the collected elements and open
   their outputs. Shared by both container drivers. Returns 0 on success,
   -1 on error (reason printed). */
static int prepare_targets_and_outputs(IAMF_ElementStreamHandle es,
                                       const es_options_t *opt,
                                       extract_target_t *targets,
                                       uint32_t *target_count,
                                       iamf_audio_element_info_t *elements) {
  if (resolve_targets(es, opt->ids_arg, targets, target_count, elements))
    return -1;
  return open_outputs(targets, *target_count, opt->type, opt->out_path);
}

/* MP4 driver: descriptor OBUs from the sample entry (configure), then one
   access unit per read_packet, fed to every target in turn (multiple
   element ids, one session). Returns 0 on success, -1 on error. */
static int extract_from_mp4(IAMF_ElementStreamHandle es,
                            const es_options_t *opt, extract_target_t *targets,
                            uint32_t *target_count,
                            iamf_audio_element_info_t *elements) {
  MP4IAMFParser par;
  IAMFHeader *header = 0;
  uint8_t *desc = 0;
  uint8_t *pkt = 0;
  uint32_t desc_size = 0, rs = 0, pktlen = 0, i = 0;
  int64_t sample_offs = 0;
  int entno = 0;
  int failed = 0;
  int ret = 0;

  mp4_iamf_parser_init(&par);
  mp4_iamf_parser_set_logger(&par, 0);
  /* returns 1 on success (the iamfdec convention), negative on error */
  if (mp4_iamf_parser_open_audio_track(&par, opt->in_path, &header) < 0) {
    fprintf(stderr, "mp4: no IAMF audio track found\n");
    mp4_iamf_parser_close(&par);
    return -1;
  }
  if (!iamf_header_read_description_OBUs(header, &desc, &desc_size)) {
    fprintf(stderr, "mp4: no descriptor OBUs\n");
    mp4_iamf_parser_close(&par);
    return -1;
  }

  /* phase 1 (configure): the descriptor OBUs of the sample entry. */
  ret = IAMF_element_stream_configure(es, desc, desc_size, &rs);
  free(desc);
  if (ret < 0 || rs != desc_size) {
    fprintf(stderr, "configure failed: %d (%u/%u)\n", ret, rs, desc_size);
    mp4_iamf_parser_close(&par);
    return -1;
  }
  if (prepare_targets_and_outputs(es, opt, targets, target_count, elements)) {
    mp4_iamf_parser_close(&par);
    return -1;
  }

  /* phase 2 (extraction): one access unit per read_packet. */
  while (!failed && mp4_iamf_parser_read_packet(&par, 0, &pkt, &pktlen,
                                                &sample_offs, &entno) >= 0) {
    for (i = 0; i < *target_count; ++i) {
      if (targets[i].dead) continue;
      if (feed_fragment(es, &targets[i], opt->type, pkt, pktlen)) {
        failed = 1;
        break;
      }
    }
    free(pkt);
  }
  mp4_iamf_parser_close(&par);
  return failed ? -1 : 0;
}

/* Raw OBU stream driver (streaming, no whole-file buffer): configure
   streams until the first frame OBU, then ONE pass over the file feeds
   every target through a shared sliding window.
   Returns 0 on success, -1 on error. */
static int extract_from_raw_stream(IAMF_ElementStreamHandle es,
                                   const es_options_t *opt,
                                   extract_target_t *targets,
                                   uint32_t *target_count,
                                   iamf_audio_element_info_t *elements) {
  FILE *in = 0;
  uint32_t frame_start = 0;

  /* phase 1 (configure): stream until the first frame OBU; the return
     value tells where the descriptor region ends. */
  in = fopen(opt->in_path, "rb");
  if (!in) {
    fprintf(stderr, "cannot read %s\n", opt->in_path);
    return -1;
  }
  if (stream_configure(es, in, &frame_start, 0)) {
    fclose(in);
    return -1;
  }
  fclose(in);

  if (prepare_targets_and_outputs(es, opt, targets, target_count, elements))
    return -1;

  /* phase 2 (extraction): ONE streaming pass, every target consumes the
     same sliding window (see feed_targets_window). */
  in = fopen(opt->in_path, "rb");
  if (!in) {
    fprintf(stderr, "cannot read %s\n", opt->in_path);
    return -1;
  }
  if (feed_targets_window(es, targets, *target_count, opt->type, in,
                          frame_start)) {
    fclose(in);
    return -1;
  }
  fclose(in);
  return 0;
}

/* Flush the codec delay tail of every PCM target, one element after
   another (dead targets are skipped). */
static void flush_pcm_targets(IAMF_ElementStreamHandle es,
                              extract_target_t *targets, uint32_t count,
                              IAMF_ElementDataType type) {
  uint32_t i = 0;

  if (type != IAMF_ELEMENT_DATA_PCM) return;
  for (i = 0; i < count; ++i) {
    extract_target_t *t = &targets[i];
    iamf_element_stream_data_t frame;
    if (t->dead) continue;
    while (IAMF_element_stream_process(es, t->element_id, type, 0, 0, 0,
                                       &frame) == IAMF_OK) {
      ++t->frames;
      if (write_frame(&t->out, &frame, type, &t->written)) break;
    }
  }
}

/* Close the outputs of every target. */
static void close_outputs(extract_target_t *targets, uint32_t count) {
  uint32_t i = 0;
  for (i = 0; i < count; ++i) output_close(&targets[i].out);
}

/* Close the session, print the per element summary and return the exit
   code: a run fails only when every target died. */
static int close_and_report(IAMF_ElementStreamHandle es,
                            extract_target_t *targets, uint32_t count,
                            IAMF_ElementDataType type) {
  uint32_t i = 0;
  int any_ok = 0;

  IAMF_element_stream_close(es);

  for (i = 0; i < count; ++i) {
    extract_target_t *t = &targets[i];
    if (t->dead) {
      printf("element %u: skipped (error)\n", t->element_id);
      continue;
    }
    any_ok = 1;
    printf(
        "extracted %llu element frame(s) of element %u into %s: %llu %s\n",
        (unsigned long long)t->frames, t->element_id, t->path,
        (unsigned long long)t->written,
        type == IAMF_ELEMENT_DATA_PCM ? "samples per channel" : "access units");
  }
  close_outputs(targets, count);
  return any_ok ? 0 : 1;
}

int main(int argc, char *argv[]) {
  es_options_t opt;
  iamf_audio_element_info_t elements[MAX_EXTRACT_ELEMENTS];
  extract_target_t targets[MAX_EXTRACT_ELEMENTS];
  uint32_t target_count = 0;
  IAMF_ElementStreamHandle es = 0;
  int is_list = 0;
  int is_mp4 = 0;
  int ret = 0;

  if (parse_arguments(argc, argv, &opt, &is_list)) return 1;

  memset(targets, 0, sizeof(targets));
  es = IAMF_element_stream_open();
  if (!es) {
    fprintf(stderr, "IAMF_element_stream_open failed\n");
    return 1;
  }

  /* container detection */
  if (detect_container(opt.in_path, &is_mp4)) {
    IAMF_element_stream_close(es);
    return 1;
  }

  /* the query command: print the elements of the stream and exit */
  if (is_list) {
    ret = do_list(es, opt.in_path, is_mp4);
    IAMF_element_stream_close(es);
    return ret ? 1 : 0;
  }

  /* extraction: one driver per container, both on the same session */
  if (is_mp4)
    ret = extract_from_mp4(es, &opt, targets, &target_count, elements);
  else
    ret = extract_from_raw_stream(es, &opt, targets, &target_count, elements);
  if (ret) goto fail;

  /* flush the codec delay tail, then the per element summary */
  flush_pcm_targets(es, targets, target_count, opt.type);
  return close_and_report(es, targets, target_count, opt.type);

fail:
  IAMF_element_stream_close(es);
  close_outputs(targets, target_count);
  return 1;
}
