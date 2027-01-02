/*
 * Copyright (c) 2018, 2020, Red Hat, Inc. All rights reserved.
 * Copyright Amazon.com Inc. or its affiliates. All Rights Reserved.
 * Copyright (c) 2025, Oracle and/or its affiliates. All rights reserved.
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

#include "gc/shared/gcCause.hpp"
#include "gc/shenandoah/heuristics/shenandoahHeuristics.hpp"
#include "gc/shenandoah/shenandoahCollectorPolicy.hpp"
#include "gc/shenandoah/shenandoahHeapRegion.inline.hpp"
#include "gc/shenandoah/shenandoahMarkingContext.inline.hpp"
#include "logging/log.hpp"
#include "logging/logTag.hpp"
#ifdef SVM
#include "memory/allocation.inline.hpp"
#endif // SVM
#include "runtime/globals_extension.hpp"
#include "utilities/quickSort.hpp"

namespace svm_gc {

// sort by decreasing garbage (so most garbage comes first)
int ShenandoahHeuristics::compare_by_garbage(RegionData a, RegionData b) {
  if (a.get_garbage() > b.get_garbage()) {
    return -1;
  } else if (a.get_garbage() < b.get_garbage()) {
    return 1;
  } else {
    return 0;
  }
}

ShenandoahHeuristics::ShenandoahHeuristics(ShenandoahSpaceInfo* space_info) :
  _start_gc_is_pending(false),
  _declined_trigger_count(0),
  _most_recent_declined_trigger_count(0),
  _space_info(space_info),
  _region_data(nullptr),
  _guaranteed_gc_interval(0),
  _cycle_start(os::elapsedTime()),
  _last_cycle_end(0),
  _gc_times_learned(0),
  _gc_time_penalties(0),
  _gc_cycle_time_history(new TruncatedSeq(Moving_Average_Samples, ShenandoahAdaptiveDecayFactor)),
  _metaspace_oom()
{
  size_t num_regions = ShenandoahHeap::heap()->num_regions();
  assert(num_regions > 0, "Sanity");

#ifndef SVM
  _region_data = NEW_C_HEAP_ARRAY(RegionData, num_regions, mtGC);
  for (size_t i = 0; i < num_regions; i++) {
    _region_data[i].clear();
  }
#else
  // Adaptive SVM only needs the candidate array when selecting a collection set.
  if (!ShenandoahHeap::svm_is_adaptive()) {
    _region_data = MmapArrayAllocator<RegionData>::allocate(num_regions, mtGC);
  }
#endif // !SVM
}

ShenandoahHeuristics::~ShenandoahHeuristics() {
#ifndef SVM
  FREE_C_HEAP_ARRAY(RegionGarbage, _region_data);
#else
  if (_region_data != nullptr) {
    MmapArrayAllocator<RegionData>::free(_region_data, ShenandoahHeap::heap()->num_regions());
  }
#endif // !SVM
}

void ShenandoahHeuristics::choose_collection_set(ShenandoahCollectionSet* collection_set) {
  assert(collection_set->is_empty(), "Must be empty");

  ShenandoahHeap* heap = ShenandoahHeap::heap();

  // Check all pinned regions have updated status before choosing the collection set.
  heap->assert_pinned_region_status();

  // Step 1. Build up the region candidates we care about, rejecting losers and accepting winners right away.

  size_t num_regions = heap->num_regions();

#ifdef SVM
  // Selection runs under the heap lock. Keep the zero-filled mapping for later cycles.
  if (_region_data == nullptr) {
    assert(ShenandoahHeap::svm_is_adaptive(), "Only adaptive-svm defers region data");
    _region_data = MmapArrayAllocator<RegionData>::allocate(num_regions, mtGC);
  }
#endif // SVM
  RegionData* candidates = _region_data;

  size_t cand_idx = 0;
#ifdef SVM
  const bool defer_evacuation = ShenandoahHeap::svm_stw_evacuation() && !heap->is_degenerated_gc_in_progress();
  size_t deferred_garbage = 0;
  size_t committed_free = 0;
  size_t occupied_regions = 0;
  size_t occupied_bytes = 0;
#endif // SVM

  size_t total_garbage = 0;

  size_t immediate_garbage = 0;
  size_t immediate_regions = 0;

  size_t free = 0;
  size_t free_regions = 0;

  for (size_t i = 0; i < num_regions; i++) {
    ShenandoahHeapRegion* region = heap->get_region(i);

#ifdef SVM
    if (region->is_image_heap_or_metaspace()) {
      // We don't collect the image heap and the metaspace
      continue;
    }

    if (region->is_empty_committed()) {
      committed_free++;
    } else if (!region->is_empty()) {
      occupied_regions++;
      occupied_bytes += region->used();
    }
#endif // SVM
    size_t garbage = region->garbage();
    total_garbage += garbage;

    if (region->is_empty()) {
      free_regions++;
      free += ShenandoahHeapRegion::region_size_bytes();
    } else if (region->is_regular()) {
      if (!region->has_live()) {
        // We can recycle it right away and put it in the free set.
        immediate_regions++;
        immediate_garbage += garbage;
        region->make_trash_immediate();
      } else {
#ifdef SVM
        if (defer_evacuation) {
          deferred_garbage += garbage;
          continue;
        }
#endif // SVM
        // This is our candidate for later consideration.
        candidates[cand_idx].set_region_and_garbage(region, garbage);
        cand_idx++;
      }
    } else if (region->is_humongous_start()) {
      // Reclaim humongous regions here, and count them as the immediate garbage
#ifdef ASSERT
      bool reg_live = region->has_live();
      bool bm_live = heap->gc_generation()->complete_marking_context()->is_marked(cast_to_oop(region->bottom()));
      assert(reg_live == bm_live,
             "Humongous liveness and marks should agree. Region live: %s; Bitmap live: %s; Region Live Words: %zu",
             BOOL_TO_STR(reg_live), BOOL_TO_STR(bm_live), region->get_live_data_words());
#endif
      if (!region->has_live()) {
        heap->trash_humongous_region_at(region);

        // Count only the start. Continuations would be counted on "trash" path
        immediate_regions++;
        immediate_garbage += garbage;
      }
    } else if (region->is_trash()) {
      // Count in just trashed collection set, during coalesced CM-with-UR
      immediate_regions++;
      immediate_garbage += garbage;
    }
  }

#ifdef SVM
  // Only whole regions can be reclaimed concurrently in this mode. Leave
  // partially live regions for degenerated or full collections, during which
  // all references are updated before any mutator resumes.
  if (defer_evacuation) {
    // Repeating concurrent marks cannot recover this space. Request one
    // stop-the-world pass if whole regions cannot restore the free reserve.
    const size_t reserve = heap->soft_max_capacity() / 100 * ShenandoahMinFreeThreshold;
    _svm_evacuation_needed = free + immediate_garbage < reserve && deferred_garbage >= reserve;
    collection_set->summarize(total_garbage, immediate_garbage, immediate_regions);
    return;
  }
#endif // SVM

  // Step 2. Look back at garbage statistics, and decide if we want to collect anything,
  // given the amount of immediately reclaimable garbage. If we do, figure out the collection set.

  assert (immediate_garbage <= total_garbage,
          "Cannot have more immediate garbage than total garbage: %zu%s vs %zu%s",
          byte_size_in_proper_unit(immediate_garbage), proper_unit_for_byte_size(immediate_garbage),
          byte_size_in_proper_unit(total_garbage),     proper_unit_for_byte_size(total_garbage));

  size_t immediate_percent = (total_garbage == 0) ? 0 : (immediate_garbage * 100 / total_garbage);

  bool select_candidates = immediate_percent <= ShenandoahImmediateThreshold;
#ifdef SVM
  // In a scheduled STW cycle the empty collection set already takes the
  // no-forwarding path. Only take it when recycling whole regions covers
  // the next refill window and leaves the evacuation reserve untouched.
  // Count occupied regions (including tails) against the turnover limit,
  // but use actual used bytes for the refill credit, as in svm_refill_pressure.
  if (cand_idx != 0 && ShenandoahHeap::svm_is_adaptive() &&
      ShenandoahActiveHeapTarget != 0 && FLAG_IS_DEFAULT(ShenandoahImmediateThreshold) &&
      heap->gc_cause() == GCCause::_shenandoah_adaptive_svm && heap->is_degenerated_gc_in_progress() &&
      !heap->has_forwarded_objects() && heap->svm_trace_workers() == 0) {
    const size_t target = ShenandoahActiveHeapTarget;
    const size_t region_size = ShenandoahHeapRegion::region_size_bytes();
    const size_t retained = occupied_bytes - immediate_garbage;
    const size_t footprint = (occupied_regions - immediate_regions) * region_size;
    const size_t available = (committed_free + immediate_regions) * region_size;
    // Use the same capacity as the non-generational free-set rebuild, even
    // when the soft maximum is below the maximum heap capacity.
    const size_t reserve = heap->max_capacity() / 100 * ShenandoahEvacReserve;
    const size_t refill = target - MIN2(retained, target);
    const size_t stranded = footprint - (occupied_bytes - total_garbage);
    const bool defer = select_candidates && footprint <= target / 2 && stranded <= target / 4 &&
                       available >= refill && available - refill >= reserve + region_size;
    if (defer) {
      select_candidates = false;
    }
    log_info(gc, ergo)("Adaptive STW: immediate %zuK, committed free %zuK, retained %zuK, stranded %zuK, "
                       "refill %zuK, reserve %zuK, defer %s", immediate_garbage / K, committed_free * region_size / K,
                       retained / K, stranded / K, refill / K, reserve / K, BOOL_TO_STR(defer));
  }
  // Only an automatic Truffle idle trace has a worker override. An abundance
  // of completely dead regions can hide sparse survivors at the end of a
  // burst. Consider packing them if the garbage exceeds both the live data
  // in these regions and one region. Keep the normal evacuation space and
  // per-region checks, and never request an extra collection for this.
  if (!select_candidates && cand_idx != 0 && heap->svm_trace_workers() != 0 && FLAG_IS_DEFAULT(ShenandoahImmediateThreshold)) {
    size_t live = 0;
    size_t garbage = 0;
    for (size_t i = 0; i < cand_idx; i++) {
      live += candidates[i].get_region()->get_live_data_bytes();
      garbage += candidates[i].get_garbage();
    }
    if (garbage > MAX2(live, ShenandoahHeapRegion::region_size_bytes())) {
      select_candidates = true;
      log_info(gc, ergo)("Truffle idle candidates: %zuK live, %zuK garbage", live / K, garbage / K);
    }
  }
#endif // SVM
  if (select_candidates) {
    choose_collection_set_from_regiondata(collection_set, candidates, cand_idx, immediate_garbage + free);
  }

  collection_set->summarize(total_garbage, immediate_garbage, immediate_regions);
}

void ShenandoahHeuristics::record_cycle_start() {
  _cycle_start = os::elapsedTime();
}

void ShenandoahHeuristics::record_cycle_end() {
  _last_cycle_end = os::elapsedTime();
}

bool ShenandoahHeuristics::should_start_gc() {
  if (_start_gc_is_pending) {
    log_trigger("GC start is already pending");
    return true;
  }
#ifndef SVM
  // Perform GC to cleanup metaspace
  if (has_metaspace_oom()) {
    // Some of vmTestbase/metaspace tests depend on following line to count GC cycles
    log_trigger("%s", GCCause::to_string(GCCause::_metadata_GC_threshold));
    accept_trigger();
    return true;
  }
#endif // !SVM
  if (_guaranteed_gc_interval > 0) {
    double last_time_ms = (os::elapsedTime() - _last_cycle_end) * 1000;
    if (last_time_ms > _guaranteed_gc_interval) {
      log_trigger("Time since last GC (%.0f ms) is larger than guaranteed interval (%zu ms)",
                   last_time_ms, _guaranteed_gc_interval);
      accept_trigger();
      return true;
    }
  }
  decline_trigger();
  return false;
}

bool ShenandoahHeuristics::should_degenerate_cycle() {
  return ShenandoahHeap::heap()->shenandoah_policy()->consecutive_degenerated_gc_count() <= ShenandoahFullGCThreshold;
}

void ShenandoahHeuristics::adjust_penalty(intx step) {
  assert(0 <= _gc_time_penalties && _gc_time_penalties <= 100,
         "In range before adjustment: %zd", _gc_time_penalties);

  if ((_most_recent_declined_trigger_count <= Penalty_Free_Declinations) && (step > 0)) {
    // Don't penalize if heuristics are not responsible for a negative outcome.  Allow Penalty_Free_Declinations following
    // previous GC for self calibration without penalty.
    step = 0;
  }

  intx new_val = _gc_time_penalties + step;
  if (new_val < 0) {
    new_val = 0;
  }
  if (new_val > 100) {
    new_val = 100;
  }
  _gc_time_penalties = new_val;

  assert(0 <= _gc_time_penalties && _gc_time_penalties <= 100,
         "In range after adjustment: %zd", _gc_time_penalties);
}

void ShenandoahHeuristics::log_trigger(const char* fmt, ...) {
  LogTarget(Info, gc) lt;
  if (lt.is_enabled()) {
    ResourceMark rm;
    LogStream ls(lt);
    ls.print_raw("Trigger", 7);
    if (ShenandoahHeap::heap()->mode()->is_generational()) {
      ls.print(" (%s)", _space_info->name());
    }
    ls.print_raw(": ", 2);
    va_list va;
    va_start(va, fmt);
    ls.vprint(fmt, va);
    va_end(va);
    ls.cr();
  }
}

void ShenandoahHeuristics::record_success_concurrent() {
  _gc_cycle_time_history->add(elapsed_cycle_time());
  _gc_times_learned++;

  adjust_penalty(Concurrent_Adjust);
}

void ShenandoahHeuristics::record_degenerated() {
  adjust_penalty(Degenerated_Penalty);
}

void ShenandoahHeuristics::record_success_full() {
  adjust_penalty(Full_Penalty);
}

void ShenandoahHeuristics::record_allocation_failure_gc() {
  // Do nothing.
}

void ShenandoahHeuristics::record_requested_gc() {
  // Assume users call System.gc() when external state changes significantly,
  // which forces us to re-learn the GC timings and allocation rates.
  _gc_times_learned = 0;
}

bool ShenandoahHeuristics::can_unload_classes() {
  return ClassUnloading;
}

bool ShenandoahHeuristics::should_unload_classes() {
  if (!can_unload_classes()) return false;
  if (has_metaspace_oom()) return true;
  return ClassUnloadingWithConcurrentMark;
}

void ShenandoahHeuristics::initialize() {
  // Nothing to do by default.
}

double ShenandoahHeuristics::elapsed_cycle_time() const {
  return os::elapsedTime() - _cycle_start;
}

} // namespace svm_gc
