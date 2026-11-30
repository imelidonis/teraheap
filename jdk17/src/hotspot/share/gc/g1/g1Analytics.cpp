/*
 * Copyright (c) 2016, 2021, Oracle and/or its affiliates. All rights reserved.
 * DO NOT ALTER OR REMOVE COPYRIGHT NOTICES OR THIS FILE HEADER.
 *
 * This code is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 only, as
 * published by the Free Software Foundation.
 *
 * This code is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License
 * version 2 for more details (a copy is included in the LICENSE file that
 * accompanied this code).
 *
 * You should have received a copy of the GNU General Public License version
 * 2 along with this work; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA.
 *
 * Please contact Oracle, 500 Oracle Parkway, Redwood Shores, CA 94065 USA
 * or visit www.oracle.com if you need additional information or have any
 * questions.
 *
 */

#include "precompiled.hpp"
#include "gc/g1/g1Analytics.hpp"
#include "gc/g1/g1Predictions.hpp"
#include "gc/shared/gc_globals.hpp"
#include "runtime/globals.hpp"
#include "runtime/os.hpp"
#include "utilities/debug.hpp"
#include "utilities/globalDefinitions.hpp"
#include "utilities/numberSeq.hpp"

// Different defaults for different number of GC threads
// They were chosen by running GCOld and SPECjbb on debris with different
//   numbers of GC threads and choosing them based on the results

// all the same
static double rs_length_diff_defaults[] = {
  0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0
};

static double cost_per_logged_card_ms_defaults[] = {
  0.01, 0.005, 0.005, 0.003, 0.003, 0.002, 0.002, 0.0015
};

// all the same
static double young_card_merge_to_scan_ratio_defaults[] = {
  1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0
};

static double young_only_cost_per_card_scan_ms_defaults[] = {
  0.015, 0.01, 0.01, 0.008, 0.008, 0.0055, 0.0055, 0.005
};

static double cost_per_byte_ms_defaults[] = {
  0.00006, 0.00003, 0.00003, 0.000015, 0.000015, 0.00001, 0.00001, 0.000009
};

// these should be pretty consistent
static double constant_other_time_ms_defaults[] = {
  5.0, 5.0, 5.0, 5.0, 5.0, 5.0, 5.0, 5.0
};

static double young_other_cost_per_region_ms_defaults[] = {
  0.3, 0.2, 0.2, 0.15, 0.15, 0.12, 0.12, 0.1
};

static double non_young_other_cost_per_region_ms_defaults[] = {
  1.0, 0.7, 0.7, 0.5, 0.5, 0.42, 0.42, 0.30
};

G1Analytics::G1Analytics(const G1Predictions* predictor) :
    _predictor(predictor),
    _recent_gc_times_ms(new TruncatedSeq(NumPrevPausesForHeuristics)),
    _concurrent_mark_remark_times_ms(new TruncatedSeq(NumPrevPausesForHeuristics)),
    _concurrent_mark_cleanup_times_ms(new TruncatedSeq(NumPrevPausesForHeuristics)),
    _alloc_rate_ms_seq(new TruncatedSeq(TruncatedSeqLength)),
    _prev_collection_pause_end_ms(0.0),
    _rs_length_diff_seq(new TruncatedSeq(TruncatedSeqLength)),
    _concurrent_refine_rate_ms_seq(new TruncatedSeq(TruncatedSeqLength)),
    _dirtied_cards_rate_ms_seq(new TruncatedSeq(TruncatedSeqLength)),
    _young_card_merge_to_scan_ratio_seq(new TruncatedSeq(TruncatedSeqLength)),
    _mixed_card_merge_to_scan_ratio_seq(new TruncatedSeq(TruncatedSeqLength)),
    _young_cost_per_card_scan_ms_seq(new TruncatedSeq(TruncatedSeqLength)),
    _mixed_cost_per_card_scan_ms_seq(new TruncatedSeq(TruncatedSeqLength)),
    _young_cost_per_card_merge_ms_seq(new TruncatedSeq(TruncatedSeqLength)),
    _mixed_cost_per_card_merge_ms_seq(new TruncatedSeq(TruncatedSeqLength)),
    _copy_cost_per_byte_ms_seq(new TruncatedSeq(TruncatedSeqLength)),
  #ifdef TWO_FACTOR_COST_MODEL_IN_CSET
    _h2_copy_cost_per_byte_ms_seq(new TruncatedSeq(TruncatedSeqLength)),
  #endif
    _constant_other_time_ms_seq(new TruncatedSeq(TruncatedSeqLength)),
    _young_other_cost_per_region_ms_seq(new TruncatedSeq(TruncatedSeqLength)),
    _non_young_other_cost_per_region_ms_seq(new TruncatedSeq(TruncatedSeqLength)),
    _pending_cards_seq(new TruncatedSeq(TruncatedSeqLength)),
    _rs_length_seq(new TruncatedSeq(TruncatedSeqLength)),
    _cost_per_byte_ms_during_cm_seq(new TruncatedSeq(TruncatedSeqLength)),
  #ifdef TWO_FACTOR_COST_MODEL_IN_CSET
    _h2_cost_per_byte_ms_during_cm_seq(new TruncatedSeq(TruncatedSeqLength)),
    _h2_cost_samples(new G1H2Samples((uint) TeraH2CostSamples)),
    _h2_survivor_share_samples(new G1H2Samples((uint) TeraH2CostSamples)),
    _h2_eden_share_samples(new G1H2Samples((uint) TeraH2CostSamples)),
    _h2_chunk_cost_per_byte_ms_seq(new TruncatedSeq(TruncatedSeqLength)),
    _h2_chunk_cost_samples(new G1H2Samples((uint) TeraH2CostSamples)),
  #endif
  #ifdef TERA_CARDS
    _h2_walk_cost_per_card_ms_seq(new TruncatedSeq(TruncatedSeqLength)),
    _h2_scan_cost_per_card_ms_seq(new TruncatedSeq(TruncatedSeqLength)),
    _h2_set_scan_cost_per_entry_ms_seq(new TruncatedSeq(TruncatedSeqLength)),
    _young_h2_walk_scanned_cards_seq(new TruncatedSeq(TruncatedSeqLength)),
    _mixed_h2_walk_scanned_cards_seq(new TruncatedSeq(TruncatedSeqLength)),
    _full_h2_walk_scanned_cards_seq(new TruncatedSeq(TruncatedSeqLength)),
  #endif
    _recent_prev_end_times_for_all_gcs_sec(new TruncatedSeq(NumPrevPausesForHeuristics)),
    _long_term_pause_time_ratio(0.0),
    _short_term_pause_time_ratio(0.0) {

  // Seed sequences with initial values.
  _recent_prev_end_times_for_all_gcs_sec->add(os::elapsedTime());
  _prev_collection_pause_end_ms = os::elapsedTime() * 1000.0;

  int index = MIN2(ParallelGCThreads - 1, 7u);

  _rs_length_diff_seq->add(rs_length_diff_defaults[index]);
  // Start with inverse of maximum STW cost.
  _concurrent_refine_rate_ms_seq->add(1/cost_per_logged_card_ms_defaults[0]);
  // Some applications have very low rates for logging cards.
  _dirtied_cards_rate_ms_seq->add(0.0);
  _young_card_merge_to_scan_ratio_seq->add(young_card_merge_to_scan_ratio_defaults[index]);
  _young_cost_per_card_scan_ms_seq->add(young_only_cost_per_card_scan_ms_defaults[index]);

  _copy_cost_per_byte_ms_seq->add(cost_per_byte_ms_defaults[index]);
 #ifdef TWO_FACTOR_COST_MODEL_IN_CSET
  _h2_copy_cost_per_byte_ms_seq->add(cost_per_byte_ms_defaults[index]);
 #endif
  _constant_other_time_ms_seq->add(constant_other_time_ms_defaults[index]);
  _young_other_cost_per_region_ms_seq->add(young_other_cost_per_region_ms_defaults[index]);
  _non_young_other_cost_per_region_ms_seq->add(non_young_other_cost_per_region_ms_defaults[index]);

#ifdef TERA_CARDS
  // The H2 scan costs start from values measured on HBase, so that an old
  // region with a large back-reference set is not predicted free before the
  // first sample. A card of the walk is mostly in memory; a set entry
  // often faults in a cold H2 page
  _h2_scan_cost_per_card_ms_seq->add(0.001);
  _h2_set_scan_cost_per_entry_ms_seq->add(0.003);
#endif

  // start conservatively (around 50ms is about right)
  _concurrent_mark_remark_times_ms->add(0.05);
  _concurrent_mark_cleanup_times_ms->add(0.20);
}

bool G1Analytics::enough_samples_available(TruncatedSeq const* seq) const {
  return seq->num() >= 3;
}

double G1Analytics::predict_in_unit_interval(TruncatedSeq const* seq) const {
  return _predictor->predict_in_unit_interval(seq);
}

size_t G1Analytics::predict_size(TruncatedSeq const* seq) const {
  return (size_t)predict_zero_bounded(seq);
}

double G1Analytics::predict_zero_bounded(TruncatedSeq const* seq) const {
  return _predictor->predict_zero_bounded(seq);
}

int G1Analytics::num_alloc_rate_ms() const {
  return _alloc_rate_ms_seq->num();
}

void G1Analytics::report_concurrent_mark_remark_times_ms(double ms) {
  _concurrent_mark_remark_times_ms->add(ms);
}

void G1Analytics::report_alloc_rate_ms(double alloc_rate) {
  _alloc_rate_ms_seq->add(alloc_rate);
}

void G1Analytics::compute_pause_time_ratios(double end_time_sec, double pause_time_ms) {
  double long_interval_ms = (end_time_sec - oldest_known_gc_end_time_sec()) * 1000.0;
  double gc_pause_time_ms = _recent_gc_times_ms->sum() - _recent_gc_times_ms->oldest() + pause_time_ms;
  _long_term_pause_time_ratio = gc_pause_time_ms / long_interval_ms;
  _long_term_pause_time_ratio = clamp(_long_term_pause_time_ratio, 0.0, 1.0);

  double short_interval_ms = (end_time_sec - most_recent_gc_end_time_sec()) * 1000.0;
  _short_term_pause_time_ratio = pause_time_ms / short_interval_ms;
  _short_term_pause_time_ratio = clamp(_short_term_pause_time_ratio, 0.0, 1.0);
}

void G1Analytics::report_concurrent_refine_rate_ms(double cards_per_ms) {
  _concurrent_refine_rate_ms_seq->add(cards_per_ms);
}

void G1Analytics::report_dirtied_cards_rate_ms(double cards_per_ms) {
  _dirtied_cards_rate_ms_seq->add(cards_per_ms);
}

void G1Analytics::report_cost_per_card_scan_ms(double cost_per_card_ms, bool for_young_gc) {
  if (for_young_gc) {
    _young_cost_per_card_scan_ms_seq->add(cost_per_card_ms);
  } else {
    _mixed_cost_per_card_scan_ms_seq->add(cost_per_card_ms);
  }
}

void G1Analytics::report_cost_per_card_merge_ms(double cost_per_card_ms, bool for_young_gc) {
  if (for_young_gc) {
    _young_cost_per_card_merge_ms_seq->add(cost_per_card_ms);
  } else {
    _mixed_cost_per_card_merge_ms_seq->add(cost_per_card_ms);
  }
}

void G1Analytics::report_card_merge_to_scan_ratio(double merge_to_scan_ratio, bool for_young_gc) {
  if (for_young_gc) {
    _young_card_merge_to_scan_ratio_seq->add(merge_to_scan_ratio);
  } else {
    _mixed_card_merge_to_scan_ratio_seq->add(merge_to_scan_ratio);
  }
}

void G1Analytics::report_rs_length_diff(double rs_length_diff) {
  _rs_length_diff_seq->add(rs_length_diff);
}

void G1Analytics::report_cost_per_byte_ms(double cost_per_byte_ms, bool mark_or_rebuild_in_progress) {
  if (mark_or_rebuild_in_progress) {
    _cost_per_byte_ms_during_cm_seq->add(cost_per_byte_ms);
  } else {
    _copy_cost_per_byte_ms_seq->add(cost_per_byte_ms);
  }
}

#ifdef TWO_FACTOR_COST_MODEL_IN_CSET
void G1Analytics::report_h2_cost_per_byte_ms(double h2_cost_per_byte_ms, bool mark_or_rebuild_in_progress) {
  if (mark_or_rebuild_in_progress) {
    _h2_cost_per_byte_ms_during_cm_seq->add(h2_cost_per_byte_ms);
  } else {
    _h2_copy_cost_per_byte_ms_seq->add(h2_cost_per_byte_ms);
  }
}

// Value at percentile `pct` of the `n` sorted samples
static double sorted_percentile(const double* sorted, uint n, uintx pct) {
  uint idx = (uint) ceil(pct * n / 100.0);
  idx = MIN2(MAX2(idx, 1u), n);
  return sorted[idx - 1];
}

G1H2Samples::G1H2Samples(uint capacity) :
  _samples(NEW_C_HEAP_ARRAY(double, capacity, mtGC)),
  _capacity(capacity),
  _num(0),
  _next(0),
  _percentile(0.0),
  _median(0.0) {
  assert(capacity >= 1 && capacity <= 256, "TeraH2CostSamples range");
}

void G1H2Samples::add(double v, uintx percentile) {
  _samples[_next] = v;
  _next = (_next + 1) % _capacity;
  _num = MIN2(_num + 1, _capacity);

  // Sort a copy (at most 256 values, once per mixed GC)
  double sorted[256];
  for (uint i = 0; i < _num; i++) {
    double x = _samples[i];
    uint j = i;
    while (j > 0 && sorted[j - 1] > x) {
      sorted[j] = sorted[j - 1];
      j--;
    }
    sorted[j] = x;
  }

  // Too few samples for a percentile: be pessimistic
  if (_num < 8) {
    _percentile = sorted[_num - 1];
    _median = sorted[_num - 1];
  } else {
    _percentile = sorted_percentile(sorted, _num, percentile);
    _median = sorted_percentile(sorted, _num, 50);
  }
}

void G1Analytics::report_h2_cost_sample(double h2_cost_per_byte_ms) {
  _h2_cost_samples->add(h2_cost_per_byte_ms, TeraH2CostPercentile);
}

void G1Analytics::report_h2_survivor_share(double share) {
  _h2_survivor_share_samples->add(MIN2(MAX2(share, 0.0), 1.0), 50);
}

void G1Analytics::report_h2_eden_share(double share) {
  _h2_eden_share_samples->add(MIN2(MAX2(share, 0.0), 1.0), 50);
}

void G1Analytics::report_h2_chunk_cost_per_byte_ms(double h2_cost_per_byte_ms) {
  _h2_chunk_cost_per_byte_ms_seq->add(h2_cost_per_byte_ms);
}

void G1Analytics::report_h2_chunk_cost_sample(double h2_cost_per_byte_ms) {
  _h2_chunk_cost_samples->add(h2_cost_per_byte_ms, TeraH2CostPercentile);
}
#endif

#ifdef TERA_CARDS
void G1Analytics::report_h2_walk_cost_per_card_ms(double cost_per_card_ms) {
  _h2_walk_cost_per_card_ms_seq->add(cost_per_card_ms);
}

void G1Analytics::report_h2_scan_cost_per_card_ms(double cost_per_card_ms) {
  _h2_scan_cost_per_card_ms_seq->add(cost_per_card_ms);
}

void G1Analytics::report_h2_set_scan_cost_per_entry_ms(double cost_per_entry_ms) {
  _h2_set_scan_cost_per_entry_ms_seq->add(cost_per_entry_ms);
}

void G1Analytics::report_h2_walk_scanned_cards(double cards, bool for_young_gc, bool full_walk) {
  if (full_walk) {
    _full_h2_walk_scanned_cards_seq->add(cards);
  } else if (for_young_gc) {
    _young_h2_walk_scanned_cards_seq->add(cards);
  } else {
    _mixed_h2_walk_scanned_cards_seq->add(cards);
  }
}

double G1Analytics::predict_h2_walk_time_ms(size_t walked_cards) const {
  return walked_cards * predict_zero_bounded(_h2_walk_cost_per_card_ms_seq);
}

double G1Analytics::predict_h2_scan_time_ms(size_t scanned_cards) const {
  return scanned_cards * predict_zero_bounded(_h2_scan_cost_per_card_ms_seq);
}

double G1Analytics::predict_h2_set_scan_time_ms(size_t set_entries) const {
  return set_entries * predict_zero_bounded(_h2_set_scan_cost_per_entry_ms_seq);
}

size_t G1Analytics::predict_h2_walk_scanned_cards(bool for_young_gc, bool full_walk, size_t fallback) const {
  if (full_walk) {
    return _full_h2_walk_scanned_cards_seq->num() > 0 ? predict_size(_full_h2_walk_scanned_cards_seq) : fallback;
  }
  TruncatedSeq const* seq = for_young_gc ? _young_h2_walk_scanned_cards_seq : _mixed_h2_walk_scanned_cards_seq;
  if (seq->num() == 0) {
    seq = _young_h2_walk_scanned_cards_seq;
  }
  return predict_size(seq);
}
#endif

void G1Analytics::report_young_other_cost_per_region_ms(double other_cost_per_region_ms) {
  _young_other_cost_per_region_ms_seq->add(other_cost_per_region_ms);
}

void G1Analytics::report_non_young_other_cost_per_region_ms(double other_cost_per_region_ms) {
  _non_young_other_cost_per_region_ms_seq->add(other_cost_per_region_ms);
}

void G1Analytics::report_constant_other_time_ms(double constant_other_time_ms) {
  _constant_other_time_ms_seq->add(constant_other_time_ms);
}

void G1Analytics::report_pending_cards(double pending_cards) {
  _pending_cards_seq->add(pending_cards);
}

void G1Analytics::report_rs_length(double rs_length) {
  _rs_length_seq->add(rs_length);
}

double G1Analytics::predict_alloc_rate_ms() const {
  return predict_zero_bounded(_alloc_rate_ms_seq);
}

double G1Analytics::predict_concurrent_refine_rate_ms() const {
  return predict_zero_bounded(_concurrent_refine_rate_ms_seq);
}

double G1Analytics::predict_dirtied_cards_rate_ms() const {
  return predict_zero_bounded(_dirtied_cards_rate_ms_seq);
}

double G1Analytics::predict_young_card_merge_to_scan_ratio() const {
  return predict_in_unit_interval(_young_card_merge_to_scan_ratio_seq);
}

size_t G1Analytics::predict_scan_card_num(size_t rs_length, bool for_young_gc) const {
  if (for_young_gc || !enough_samples_available(_mixed_card_merge_to_scan_ratio_seq)) {
    return (size_t)(rs_length * predict_young_card_merge_to_scan_ratio());
  } else {
    return (size_t)(rs_length * predict_in_unit_interval(_mixed_card_merge_to_scan_ratio_seq));
  }
}

double G1Analytics::predict_card_merge_time_ms(size_t card_num, bool for_young_gc) const {
  if (for_young_gc || !enough_samples_available(_mixed_cost_per_card_merge_ms_seq)) {
    return card_num * predict_zero_bounded(_young_cost_per_card_merge_ms_seq);
  } else {
    return card_num * predict_zero_bounded(_mixed_cost_per_card_merge_ms_seq);
  }
}

double G1Analytics::predict_card_scan_time_ms(size_t card_num, bool for_young_gc) const {
  if (for_young_gc || !enough_samples_available(_mixed_cost_per_card_scan_ms_seq)) {
    return card_num * predict_zero_bounded(_young_cost_per_card_scan_ms_seq);
  } else {
    return card_num * predict_zero_bounded(_mixed_cost_per_card_scan_ms_seq);
  }
}

double G1Analytics::predict_object_copy_time_ms_during_cm(size_t bytes_to_copy) const {
  if (!enough_samples_available(_cost_per_byte_ms_during_cm_seq)) {
    return (1.1 * bytes_to_copy) * predict_zero_bounded(_copy_cost_per_byte_ms_seq);
  } else {
    return bytes_to_copy * predict_zero_bounded(_cost_per_byte_ms_during_cm_seq);
  }
}

#ifdef TWO_FACTOR_COST_MODEL_IN_CSET
double G1Analytics::predict_h2_object_copy_time_ms_during_cm(size_t h2_bytes_to_copy) const {
  if (!enough_samples_available(_h2_cost_per_byte_ms_during_cm_seq)) {
    return (1.1 * h2_bytes_to_copy) * predict_zero_bounded(_h2_copy_cost_per_byte_ms_seq);
  } else {
    return h2_bytes_to_copy * predict_zero_bounded(_h2_cost_per_byte_ms_during_cm_seq);
  }
}
#endif

double G1Analytics::predict_object_copy_time_ms(size_t bytes_to_copy, bool during_concurrent_mark) const {
  if (during_concurrent_mark) {
    return predict_object_copy_time_ms_during_cm(bytes_to_copy);
  } else {
    return bytes_to_copy * predict_zero_bounded(_copy_cost_per_byte_ms_seq);
  }
}

#ifdef TWO_FACTOR_COST_MODEL_IN_CSET
double G1Analytics::predict_h2_object_copy_time_ms(size_t h2_bytes_to_copy, bool during_concurrent_mark) const {
  if (during_concurrent_mark) {
    return predict_h2_object_copy_time_ms_during_cm(h2_bytes_to_copy);
  } else {
    return h2_bytes_to_copy * predict_zero_bounded(_h2_copy_cost_per_byte_ms_seq);
  }
}

double G1Analytics::predict_h2_object_copy_time_ms_conservative(size_t h2_bytes_to_copy, bool during_concurrent_mark) const {
  const double avg_ms = predict_h2_object_copy_time_ms(h2_bytes_to_copy, during_concurrent_mark);
  if (TeraH2CostPercentile == 0 || _h2_cost_samples->num() == 0) {
    return avg_ms;
  }
  return MAX2(avg_ms, h2_bytes_to_copy * _h2_cost_samples->percentile());
}

double G1Analytics::predict_h2_chunk_copy_time_ms(size_t h2_bytes_to_copy, bool during_concurrent_mark) const {
  if (_h2_chunk_cost_per_byte_ms_seq->num() == 0) {
    return predict_h2_object_copy_time_ms(h2_bytes_to_copy, during_concurrent_mark);
  }
  return h2_bytes_to_copy * predict_zero_bounded(_h2_chunk_cost_per_byte_ms_seq);
}

double G1Analytics::predict_h2_chunk_copy_time_ms_conservative(size_t h2_bytes_to_copy, bool during_concurrent_mark) const {
  if (_h2_chunk_cost_per_byte_ms_seq->num() == 0) {
    return predict_h2_object_copy_time_ms_conservative(h2_bytes_to_copy, during_concurrent_mark);
  }
  const double avg_ms = predict_h2_chunk_copy_time_ms(h2_bytes_to_copy, during_concurrent_mark);
  if (TeraH2CostPercentile == 0 || _h2_chunk_cost_samples->num() == 0) {
    return avg_ms;
  }
  return MAX2(avg_ms, h2_bytes_to_copy * _h2_chunk_cost_samples->percentile());
}
#endif

double G1Analytics::predict_constant_other_time_ms() const {
  return predict_zero_bounded(_constant_other_time_ms_seq);
}

double G1Analytics::predict_young_other_time_ms(size_t young_num) const {
  return young_num * predict_zero_bounded(_young_other_cost_per_region_ms_seq);
}

double G1Analytics::predict_non_young_other_time_ms(size_t non_young_num) const {
  return non_young_num * predict_zero_bounded(_non_young_other_cost_per_region_ms_seq);
}

double G1Analytics::predict_remark_time_ms() const {
  return predict_zero_bounded(_concurrent_mark_remark_times_ms);
}

double G1Analytics::predict_cleanup_time_ms() const {
  return predict_zero_bounded(_concurrent_mark_cleanup_times_ms);
}

size_t G1Analytics::predict_rs_length() const {
  return predict_size(_rs_length_seq) + predict_size(_rs_length_diff_seq);
}

size_t G1Analytics::predict_pending_cards() const {
  return predict_size(_pending_cards_seq);
}

double G1Analytics::oldest_known_gc_end_time_sec() const {
  return _recent_prev_end_times_for_all_gcs_sec->oldest();
}

double G1Analytics::most_recent_gc_end_time_sec() const {
  return _recent_prev_end_times_for_all_gcs_sec->last();
}

void G1Analytics::update_recent_gc_times(double end_time_sec,
                                         double pause_time_ms) {
  _recent_gc_times_ms->add(pause_time_ms);
  _recent_prev_end_times_for_all_gcs_sec->add(end_time_sec);
}

void G1Analytics::report_concurrent_mark_cleanup_times_ms(double ms) {
  _concurrent_mark_cleanup_times_ms->add(ms);
}
