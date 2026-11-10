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

#ifndef SHARE_GC_G1_G1POLICY_HPP
#define SHARE_GC_G1_G1POLICY_HPP

#include "gc/g1/g1CollectorState.hpp"
#include "gc/g1/g1ConcurrentStartToMixedTimeTracker.hpp"
#include "gc/g1/g1GCPhaseTimes.hpp"
#include "gc/g1/g1HeapRegionAttr.hpp"
#include "gc/g1/g1MMUTracker.hpp"
#include "gc/g1/g1OldGenAllocationTracker.hpp"
#include "gc/g1/g1RemSetTrackingPolicy.hpp"
#include "gc/g1/g1Predictions.hpp"
#include "gc/g1/g1YoungGenSizer.hpp"
#include "gc/shared/gcCause.hpp"
#include "utilities/pair.hpp"

// A G1Policy makes policy decisions that determine the
// characteristics of the collector.  Examples include:
//   * choice of collection set.
//   * when to collect.

class HeapRegion;
class G1CollectionSet;
class G1CollectionSetCandidates;
class G1CollectionSetChooser;
class G1IHOPControl;
class G1Analytics;
class G1SurvivorRegions;
class GCPolicyCounters;
class STWGCTimer;

class G1Policy: public CHeapObj<mtGC> {
 private:

  static G1IHOPControl* create_ihop_control(const G1OldGenAllocationTracker* old_gen_alloc_tracker,
                                            const G1Predictions* predictor);
  // Update the IHOP control with necessary statistics.
  void update_ihop_prediction(double mutator_time_s,
                              size_t young_gen_size,
                              bool this_gc_was_young_only);
  void report_ihop_statistics();

  G1Predictions _predictor;
  G1Analytics* _analytics;
  G1RemSetTrackingPolicy _remset_tracker;
  G1MMUTracker* _mmu_tracker;

  // Tracking the allocation in the old generation between
  // two GCs.
  G1OldGenAllocationTracker _old_gen_alloc_tracker;
  G1IHOPControl* _ihop_control;

  GCPolicyCounters* _policy_counters;

  double _full_collection_start_sec;

  uint _young_list_target_length;
  uint _young_list_fixed_length;

  // The max number of regions we can extend the eden by while the GC
  // locker is active. This should be >= _young_list_target_length;
  uint _young_list_max_length;

  // The survivor rate groups below must be initialized after the predictor because they
  // indirectly use it through the "this" object passed to their constructor.
  G1SurvRateGroup* _eden_surv_rate_group;
  G1SurvRateGroup* _survivor_surv_rate_group;

  double _reserve_factor;
  // This will be set when the heap is expanded
  // for the first time during initialization.
  uint   _reserve_regions;

  G1YoungGenSizer _young_gen_sizer;

  uint _free_regions_at_end_of_collection;

#ifdef TWO_FACTOR_COST_MODEL_IN_CSET
  // H2 (SH) predictions of the old regions chosen for the current mixed
  // GC, for the [H2_CSET] statistics line, and the state that decides
  // whether the next mixed GC predicts the H2 cost pessimistically
  struct H2CSetInfo {
    bool   conservative;            // Initial regions used the pessimistic H2 cost
    uint   initial_regions;
    uint   optional_regions;        // Prepared by the old region selection
    size_t initial_h2_bytes;        // Predicted bytes to H2 of the initial regions
    double initial_h2_ms;           // Their H2 time with the cost used
    double initial_h2_avg_ms;       // Their H2 time with the average cost
    size_t optional_h2_bytes;       // Predicted bytes to H2 of optional regions evacuated
    double percentile_ms_per_byte;  // Recent H2 costs at the selection
    double median_ms_per_byte;
    double avg_ms_per_byte;
    size_t survivor_bytes;          // Survivor bytes in the collection set
    double survivor_share;          // Learned share of them that goes to H2
    size_t survivor_h2_bytes;       // Predicted bytes to H2 of the survivors
    double survivor_h2_ms;          // Their H2 time, taken from the old regions' time
    size_t eden_bytes;              // Eden bytes in the collection set
    double eden_share;              // Learned share of them that goes to H2
    size_t eden_h2_bytes;           // Predicted bytes to H2 of the eden regions
    double eden_h2_ms;              // Their H2 time, taken from the old regions' time
    // TeraH2Shadow: predicted H2 bytes that land in free pool chunks (DRAM)
    // cost the chunk price, the rest the file price
    size_t budget_bytes;            // Free pool bytes at the selection
    size_t budget_left;             // Not yet given to predicted bytes (0 outside the selection)
    size_t pred_chunk_bytes;        // Predicted H2 bytes of the evacuated regions in chunks
    size_t pred_file_bytes;         // ... in the H2 file
    double chunk_ms_per_byte;       // Prices used at the selection
    double file_ms_per_byte;
    bool   last_evac_failed;        // The last pause had an evacuation failure

    H2CSetInfo() : last_evac_failed(false) { reset(); }
    void reset() {
      conservative = false;
      initial_regions = 0; optional_regions = 0;
      initial_h2_bytes = 0; initial_h2_ms = 0.0; initial_h2_avg_ms = 0.0;
      optional_h2_bytes = 0;
      percentile_ms_per_byte = 0.0; median_ms_per_byte = 0.0; avg_ms_per_byte = 0.0;
      survivor_bytes = 0; survivor_share = 0.0; survivor_h2_bytes = 0; survivor_h2_ms = 0.0;
      eden_bytes = 0; eden_share = 0.0; eden_h2_bytes = 0; eden_h2_ms = 0.0;
      budget_bytes = 0; budget_left = 0; pred_chunk_bytes = 0; pred_file_bytes = 0;
      chunk_ms_per_byte = 0.0; file_ms_per_byte = 0.0;
    }
  };
  H2CSetInfo _h2_cset;

  // True if the initial old regions of the next mixed GC should use the
  // pessimistic H2 cost: TeraH2CostPercentile is on, the last pause had
  // no evacuation failure, and the last pause left more free regions than
  // the reserve. Otherwise G1 reclaims space with the average H2 cost.
  bool use_conservative_h2_cost() const;

public:
  // Predicted H2 copy time (ms) of the young regions of a mixed GC, with
  // `survivor_bytes` survivor and `eden_bytes` eden bytes in the collection
  // set; 0 outside the mixed phase. The collection set takes it from the
  // time left for the old regions. Labeled objects in young regions move
  // to H2 in mixed GCs, but no h2_marked_bytes counts them. Call it once
  // per pause.
  double predict_young_h2_copy_time_ms(size_t survivor_bytes, size_t eden_bytes);

private:
  // Count an initial old region in _h2_cset
  void add_h2_initial_region(size_t h2_bytes, bool h2_conservative);

  // Predicted H2 copy time (ms) of `h2_bytes` bytes: the part that fits in
  // the TeraH2Shadow budget left at the chunk price, the rest at the file
  // price. Without shadow (budget 0) all bytes cost the file price.
  double predict_h2_copy_time_ms(size_t h2_bytes, bool h2_conservative) const;

  // TeraH2FileCostFactor with TeraH2Shadow, else 1
  double h2_file_cost_factor() const;

  // Give `h2_bytes` predicted bytes the budget they use; with `count` they
  // are counted in the predicted chunk / file bytes of this pause
  void use_h2_budget(size_t h2_bytes, bool count);

  // Print the [H2_CSET] line of a mixed GC (TeraHeapStatistics), with the
  // bytes moved to H2 from eden, survivor and old regions, and the bytes
  // and time per destination (pool chunk / H2 file)
  void print_h2_cset_info(size_t h2_bytes, double h2_ms, size_t eden_h2_bytes,
                          size_t survivor_h2_bytes, size_t old_h2_bytes,
                          size_t chunk_bytes, double chunk_ms,
                          size_t file_bytes, double file_ms) const;
#endif

  // These values are predictions of how much we think will survive in each
  // section of the heap.
  size_t _predicted_surviving_bytes_from_survivor;
  size_t _predicted_surviving_bytes_from_old;

  size_t _rs_length;

  size_t _rs_length_prediction;

  size_t _pending_cards_at_gc_start;

  G1ConcurrentStartToMixedTimeTracker _concurrent_start_to_mixed;

  bool should_update_surv_rate_group_predictors() {
    return collector_state()->in_young_only_phase() && !collector_state()->mark_or_rebuild_in_progress();
  }

  double logged_cards_processing_time() const;
public:
  const G1Predictions& predictor() const { return _predictor; }
  const G1Analytics* analytics()   const { return const_cast<const G1Analytics*>(_analytics); }

  G1RemSetTrackingPolicy* remset_tracker() { return &_remset_tracker; }

  G1OldGenAllocationTracker* old_gen_alloc_tracker() { return &_old_gen_alloc_tracker; }

  void set_region_eden(HeapRegion* hr) {
    hr->set_eden();
    hr->install_surv_rate_group(_eden_surv_rate_group);
  }

  void set_region_survivor(HeapRegion* hr) {
    assert(hr->is_survivor(), "pre-condition");
    hr->install_surv_rate_group(_survivor_surv_rate_group);
  }

  // True if the young region `hr` was a survivor region before this pause.
  // At the start of the pause convert_to_eden() relabels the survivors as
  // eden, but they keep the survivor rate group until the pause frees them.
  bool was_survivor_region(const HeapRegion* hr) const {
    return hr->surv_rate_group() == _survivor_surv_rate_group;
  }

  void record_rs_length(size_t rs_length) {
    _rs_length = rs_length;
  }

  double predict_base_elapsed_time_ms(size_t num_pending_cards) const;

private:
  double predict_base_elapsed_time_ms(size_t num_pending_cards, size_t rs_length) const;

  // With h2_conservative, the H2 part uses the pessimistic H2 cost
  double predict_region_copy_time_ms(HeapRegion* hr, bool h2_conservative = false) const;

public:

  double predict_eden_copy_time_ms(uint count, size_t* bytes_to_copy = NULL) const;
  double predict_region_non_copy_time_ms(HeapRegion* hr, bool for_young_gc) const;
  double predict_region_total_time_ms(HeapRegion* hr, bool for_young_gc, bool h2_conservative = false) const;

#ifdef TERA_CARDS
  // Pause-time model of the H2 card scan (TeraH2ScanPauseModel).
  //
  // The H2 card scan runs outside G1's timed phases, so without the model
  // it is part of the "constant other" time, one average over all pauses.
  // With the model, G1 learns the cost per card of the walk of the H2 card
  // table, of the runs it scans and of the back-reference set scan, and
  // predicts:
  //  - for every pause: the walk, and the dirty and young cards it scans
  //    (in a mixed GC without the set scan: every old card)
  //  - for each old region of a mixed GC: the cards of its set
  // The region part enters the pause-time checks of the collection set and
  // of the optional regions, but not the regions' GC efficiency (their
  // ranking), unless TeraH2ScanCostInEfficiency.

  // Measure the H2 card scan of each pause (for the model or statistics)
  static bool h2_scan_measured() { return EnableTeraHeap && (TeraH2ScanPauseModel || TeraHeapStatistics); }

  // The H2 card scan time of a pause that does not depend on the old
  // regions of the collection set
  double predict_h2_base_time_ms() const;
  // The set scan time of old region hr in a mixed GC (0 when mixed GCs do
  // not scan the sets)
  double predict_region_h2_scan_time_ms(HeapRegion* hr) const;
  // TeraMixedDeferExpensiveRegions: the minimum old region at 'idx' of the
  // candidates is too expensive to scan for. If its reclaimable bytes fit
  // in what is left of the waste allowance, remove it from the candidates
  // (it stays an old region until the next marking) and return true
  bool defer_expensive_region(G1CollectionSetCandidates* candidates, uint idx);

  // At the start of the H2 card scan (TeraHeapStatistics): the prediction
  // for this pause, printed with the measurement
  void record_h2_scan_prediction();
  // After the H2 card walk of a pause. The times are summed over the
  // workers; 'full_walk': it scanned the old cards too. 'mask_scanned_cards':
  // the part of 'scanned_cards' in the H2 regions of the region mask
  // (G1TeraBackRefScan): it counts for the cost per card, not for the
  // number of cards a walk scans
  void record_h2_walk(double task_ms, uint workers, double sum_walk_ms, double sum_scan_ms,
                      size_t walked_cards, size_t scanned_cards, size_t mask_scanned_cards, bool full_walk);
  // After each scan of the back-reference sets of a pause. 'set_entries':
  // the summed set sizes of the regions it scanned for
  void record_h2_set_scan(double task_ms, uint workers, double sum_scan_ms, size_t scanned_cards,
                          size_t set_entries);

private:
  double _h2_task_ms = 0.0;          // wall time of the H2 scan tasks of this pause
  double _h2_walk_ms = 0.0;          // average per worker: walking the card table
  double _h2_scan_ms = 0.0;          // average per worker: scanning the walk's runs
  double _h2_set_scan_ms = 0.0;      // average per worker: scanning set cards
  size_t _h2_walked_cards = 0;
  size_t _h2_walk_scanned_cards = 0;
  size_t _h2_mask_scanned_cards = 0;
  size_t _h2_set_scanned_cards = 0;
  size_t _h2_set_entries = 0;
  bool   _h2_walk_ran = false;
  bool   _h2_full_walk = false;
  double _h2_predicted_ms = 0.0;

  // H2 card-table entries up to the H2 top
  size_t h2_used_cards() const;
  // Old cards a full walk scans: learned, or the last concurrent H2 root
  // scan's count
  size_t h2_full_walk_cards() const;
  void report_h2_card_scan(bool for_young_gc, bool update_stats);

public:
#endif

  void cset_regions_freed() {
    bool update = should_update_surv_rate_group_predictors();

    _eden_surv_rate_group->all_surviving_words_recorded(predictor(), update);
    _survivor_surv_rate_group->all_surviving_words_recorded(predictor(), update);
  }

  G1MMUTracker* mmu_tracker() {
    return _mmu_tracker;
  }

  const G1MMUTracker* mmu_tracker() const {
    return _mmu_tracker;
  }

  double max_pause_time_ms() const {
    return _mmu_tracker->max_gc_time() * 1000.0;
  }

private:
  G1CollectionSet* _collection_set;
  double average_time_ms(G1GCPhaseTimes::GCParPhases phase) const;
#ifdef TWO_FACTOR_COST_MODEL_IN_CSET
  double average_time_without_h2_ms(G1GCPhaseTimes::GCParPhases phase, TeraStatistics::evac_phase which_phase) const;
#endif
  double other_time_ms(double pause_time_ms) const;

  double young_other_time_ms() const;
  double non_young_other_time_ms() const;
  double constant_other_time_ms(double pause_time_ms) const;

  G1CollectionSetChooser* cset_chooser() const;

  // Stash a pointer to the g1 heap.
  G1CollectedHeap* _g1h;

  STWGCTimer*     _phase_times_timer;
  // Lazily initialized
  mutable G1GCPhaseTimes* _phase_times;

  // This set of variables tracks the collector efficiency, in order to
  // determine whether we should initiate a new marking.
  double _mark_remark_start_sec;
  double _mark_cleanup_start_sec;

  // Updates the internal young list maximum and target lengths. Returns the
  // unbounded young list target length. If no rs_length parameter is passed,
  // predict the RS length using the prediction model, otherwise use the
  // given rs_length as the prediction.
  uint update_young_list_max_and_target_length();
  uint update_young_list_max_and_target_length(size_t rs_length);

  // Update the young list target length either by setting it to the
  // desired fixed value or by calculating it using G1's pause
  // prediction model.
  // Returns the unbounded young list target length.
  uint update_young_list_target_length(size_t rs_length);

  // Calculate and return the minimum desired young list target
  // length. This is the minimum desired young list length according
  // to the user's inputs.
  uint calculate_young_list_desired_min_length(uint base_min_length) const;

  // Calculate and return the maximum desired young list target
  // length. This is the maximum desired young list length according
  // to the user's inputs.
  uint calculate_young_list_desired_max_length() const;

  // Calculate and return the maximum young list target length that
  // can fit into the pause time goal. The parameters are: rs_length
  // represent the prediction of how large the young RSet lengths will
  // be, base_min_length is the already existing number of regions in
  // the young list, min_length and max_length are the desired min and
  // max young list length according to the user's inputs.
  uint calculate_young_list_target_length(size_t rs_length,
                                          uint base_min_length,
                                          uint desired_min_length,
                                          uint desired_max_length) const;

  // Result of the bounded_young_list_target_length() method, containing both the
  // bounded as well as the unbounded young list target lengths in this order.
  typedef Pair<uint, uint, StackObj> YoungTargetLengths;
  YoungTargetLengths young_list_target_lengths(size_t rs_length) const;

  void update_rs_length_prediction();
  void update_rs_length_prediction(size_t prediction);

  size_t predict_bytes_to_copy(HeapRegion* hr) const;
#ifdef TWO_FACTOR_COST_MODEL_IN_CSET
  size_t predict_h2_bytes_to_copy(HeapRegion* hr) const;
#endif
  double predict_survivor_regions_evac_time() const;

  // Check whether a given young length (young_length) fits into the
  // given target pause time and whether the prediction for the amount
  // of objects to be copied for the given length will fit into the
  // given free space (expressed by base_free_regions).  It is used by
  // calculate_young_list_target_length().
  bool predict_will_fit(uint young_length, double base_time_ms,
                        uint base_free_regions, double target_pause_time_ms) const;

public:
  size_t pending_cards_at_gc_start() const { return _pending_cards_at_gc_start; }

  // Calculate the minimum number of old regions we'll add to the CSet
  // during a mixed GC.
  uint calc_min_old_cset_length(G1CollectionSetCandidates* candidates) const;

  // Calculate the maximum number of old regions we'll add to the CSet
  // during a mixed GC.
  uint calc_max_old_cset_length() const;

  // Returns the given amount of reclaimable bytes (that represents
  // the amount of reclaimable space still to be collected) as a
  // percentage of the current heap capacity.
  double reclaimable_bytes_percent(size_t reclaimable_bytes) const;

private:
  void clear_collection_set_candidates();
  // Sets up marking if proper conditions are met.
  void maybe_start_marking();
  // Manage time-to-mixed tracking.
  void update_time_to_mixed_tracking(G1GCPauseType gc_type, double start, double end);
  // Record the given STW pause with the given start and end times (in s).
  void record_pause(G1GCPauseType gc_type, double start, double end);

  bool should_update_gc_stats();

  void update_gc_pause_time_ratios(G1GCPauseType gc_type, double start_sec, double end_sec);

  // Indicate that we aborted marking before doing any mixed GCs.
  void abort_time_to_mixed_tracking();

  // Record and log stats before not-full collection.
  void record_concurrent_refinement_stats();

public:

  G1Policy(STWGCTimer* gc_timer);

  virtual ~G1Policy();

  G1CollectorState* collector_state() const;

  G1GCPhaseTimes* phase_times() const;

  // Check the current value of the young list RSet length and
  // compare it against the last prediction. If the current value is
  // higher, recalculate the young list target length prediction.
  void revise_young_list_target_length_if_necessary(size_t rs_length);

  // This should be called after the heap is resized.
  void record_new_heap_size(uint new_number_of_regions);

  void init(G1CollectedHeap* g1h, G1CollectionSet* collection_set);

  void note_gc_start();

  bool need_to_start_conc_mark(const char* source, size_t alloc_word_size = 0);

  bool concurrent_operation_is_full_mark(const char* msg = NULL);

  bool about_to_start_mixed_phase() const;

  // Record the start and end of an evacuation pause.
  void record_collection_pause_start(double start_time_sec);
  void record_collection_pause_end(double pause_time_ms, bool concurrent_operation_is_full_mark);

  // Record the start and end of a full collection.
  void record_full_collection_start();
  void record_full_collection_end();

  // Must currently be called while the world is stopped.
  void record_concurrent_mark_init_end();

  // Record start and end of remark.
  void record_concurrent_mark_remark_start();
  void record_concurrent_mark_remark_end();

  // Record start, end, and completion of cleanup.
  void record_concurrent_mark_cleanup_start();
  void record_concurrent_mark_cleanup_end(bool has_rebuilt_remembered_sets);
  size_t _mark_cycle_id;

  void print_phases();

  bool next_gc_should_be_mixed(const char* true_action_str,
                               const char* false_action_str) const;

  // Amount of allowed waste in bytes in the collection set.
  size_t allowed_waste_in_collection_set() const;
  // Calculate and return the number of initial and optional old gen regions from
  // the given collection set candidates and the remaining time.
  void calculate_old_collection_set_regions(G1CollectionSetCandidates* candidates,
                                            double time_remaining_ms,
                                            uint& num_initial_regions,
                                            uint& num_optional_regions);

  // Calculate the number of optional regions from the given collection set candidates,
  // the remaining time and the maximum number of these regions and return the number
  // of actually selected regions in num_optional_regions.
  void calculate_optional_collection_set_regions(G1CollectionSetCandidates* candidates,
                                                 uint const max_optional_regions,
                                                 double time_remaining_ms,
                                                 uint& num_optional_regions);

  // Returns whether a collection should be done proactively, taking into
  // account the current number of free regions and the expected survival
  // rates in each section of the heap.
  bool preventive_collection_required(uint region_count);

private:

  // Predict the number of bytes of surviving objects from survivor and old
  // regions and update the associated members.
  void update_survival_estimates_for_next_collection();

  // Set the state to start a concurrent marking cycle and clear
  // _initiate_conc_mark_if_possible because it has now been
  // acted on.
  void initiate_conc_mark();

public:
  // This sets the initiate_conc_mark_if_possible() flag to start a
  // new cycle, as long as we are not already in one. It's best if it
  // is called during a safepoint when the test whether a cycle is in
  // progress or not is stable.
  bool force_concurrent_start_if_outside_cycle(GCCause::Cause gc_cause);

  // This is called at the very beginning of an evacuation pause (it
  // has to be the first thing that the pause does). If
  // initiate_conc_mark_if_possible() is true, and the concurrent
  // marking thread has completed its work during the previous cycle,
  // it will set in_concurrent_start_gc() to so that the pause does
  // the concurrent start work and start a marking cycle.
  void decide_on_conc_mark_initiation();

  size_t young_list_target_length() const { return _young_list_target_length; }
  // The minimum young generation length of G1 (G1NewSizePercent)
  uint min_young_length() const { return _young_gen_sizer.min_desired_young_length(); }

  bool should_allocate_mutator_region() const;

  bool can_expand_young_list() const;

  uint young_list_max_length() const {
    return _young_list_max_length;
  }

  bool use_adaptive_young_list_length() const;

  void transfer_survivors_to_cset(const G1SurvivorRegions* survivors);

private:
  //
  // Survivor regions policy.
  //

  // Current tenuring threshold, set to 0 if the collector reaches the
  // maximum amount of survivors regions.
  uint _tenuring_threshold;

  // The limit on the number of regions allocated for survivors.
  uint _max_survivor_regions;

  AgeTable _survivors_age_table;

  size_t desired_survivor_size(uint max_regions) const;

  // Fraction used when predicting how many optional regions to include in
  // the CSet. This fraction of the available time is used for optional regions,
  // the rest is used to add old regions to the normal CSet.
  double optional_prediction_fraction() { return 0.2; }

public:
  // Fraction used when evacuating the optional regions. This fraction of the
  // remaining time is used to choose what regions to include in the evacuation.
  double optional_evacuation_fraction() { return 0.75; }

  uint tenuring_threshold() const { return _tenuring_threshold; }

  uint max_survivor_regions() {
    return _max_survivor_regions;
  }

  void note_start_adding_survivor_regions() {
    _survivor_surv_rate_group->start_adding_regions();
  }

  void note_stop_adding_survivor_regions() {
    _survivor_surv_rate_group->stop_adding_regions();
  }

  void record_age_table(AgeTable* age_table) {
    _survivors_age_table.merge(age_table);
  }

  void print_age_table();

  void update_max_gc_locker_expansion();

  void update_survivors_policy();
};

#endif // SHARE_GC_G1_G1POLICY_HPP
