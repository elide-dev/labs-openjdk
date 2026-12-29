/*
 * Copyright (c) 2015, 2021, Red Hat, Inc. All rights reserved.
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


#include "classfile/classLoaderData.hpp"
#include "code/nmethod.hpp"
#include "gc/shenandoah/shenandoahClosures.inline.hpp"
#include "gc/shenandoah/shenandoahHeap.inline.hpp"
#include "gc/shenandoah/shenandoahPhaseTimings.hpp"
#include "gc/shenandoah/shenandoahRootProcessor.inline.hpp"
#include "gc/shenandoah/shenandoahStackWatermark.hpp"
#include "memory/iterator.hpp"
#include "memory/resourceArea.hpp"
#include "runtime/javaThread.hpp"
#include "runtime/stackWatermarkSet.inline.hpp"
#include "runtime/threads.hpp"

namespace svm_gc {

#ifndef SVM
ShenandoahJavaThreadsIterator::ShenandoahJavaThreadsIterator(ShenandoahPhaseTimings::Phase phase, uint n_workers) :
  _threads(),
  _length(_threads.length()),
  _stride(MAX2(1u, _length / n_workers / _chunks_per_worker)),
  _claimed(0),
  _phase(phase) {
}

uint ShenandoahJavaThreadsIterator::claim() {
  return Atomic::fetch_then_add(&_claimed, _stride, memory_order_relaxed);
}

void ShenandoahJavaThreadsIterator::threads_do(ThreadClosure* cl, uint worker_id) {
  ShenandoahWorkerTimingsTracker timer(_phase, ShenandoahPhaseTimings::ThreadRoots, worker_id);
  for (uint i = claim(); i < _length; i = claim()) {
    for (uint t = i; t < MIN2(_length, i + _stride); t++) {
      cl->do_thread(thread_at(t));
    }
  }
}
#endif // !SVM

ShenandoahThreadRoots::ShenandoahThreadRoots(ShenandoahPhaseTimings::Phase phase, bool is_par) :
  _phase(phase), _is_par(is_par) {
  Threads::change_thread_claim_token();
#ifdef SVM
  stack_frames = Threads::set_java_stack_frames();
  code_infos = Threads::set_java_code_infos();
#endif // SVM
}

void ShenandoahThreadRoots::oops_do(OopClosure* oops_cl, NMethodClosure* code_cl, uint worker_id) {
  ShenandoahWorkerTimingsTracker timer(_phase, ShenandoahPhaseTimings::ThreadRoots, worker_id);
  ResourceMark rm;
  Threads::possibly_parallel_oops_do(_is_par, oops_cl, code_cl);
}

void ShenandoahThreadRoots::threads_do(ThreadClosure* tc, uint worker_id) {
  ShenandoahWorkerTimingsTracker timer(_phase, ShenandoahPhaseTimings::ThreadRoots, worker_id);
  ResourceMark rm;
  Threads::possibly_parallel_threads_do(_is_par, tc);
}

ShenandoahThreadRoots::~ShenandoahThreadRoots() {
  Threads::assert_all_threads_claimed();
#ifdef SVM
  Threads::free_java_stack_frames(stack_frames);
  Threads::free_java_code_infos(code_infos);
#endif // SVM
}

#ifdef SVM
// Also scans the metaspace regions, which come before the image heap regions and are treated like
// the open image heap (see ShenandoahMetaspace).
static int open_image_heap_and_metaspace_regions() {
  return SVMGlobalData::_metaspace_regions + SVMGlobalData::_open_image_heap_regions;
}

ShenandoahOpenImageHeapRoots::ShenandoahOpenImageHeapRoots(ShenandoahPhaseTimings::Phase phase, uint n_workers) :
  _semaphore(MIN(open_image_heap_and_metaspace_regions(), n_workers)),
  _phase(phase),
#ifdef ASSERT
  _processed_regions(0),
#endif
  _max_regions_per_thread((open_image_heap_and_metaspace_regions() + (n_workers - 1)) / n_workers) {
  if (ShenandoahImageHeapPageFilter && UseCompressedOops &&
      (phase == ShenandoahPhaseTimings::degen_gc_stw_mark || phase == ShenandoahPhaseTimings::degen_gc_update_roots)) {
    _unchanged = snapshot_image_pages();
  }
}

// The layout of ordinary image objects is fixed at image build time. Record all
// reference slots, including nulls, while performing the first scan.
// Never cache their contents: a write to the image can introduce a new root.
class ShenandoahImageSlotRecorder : public OopClosure {
  OopClosure* const _closure;
  const uintptr_t _base;
  const uintptr_t _first;
  BitMapView _slots;
  bool _valid;

public:
  ShenandoahImageSlotRecorder(OopClosure* closure, HeapWord* base, uintx* bits, size_t count, uintptr_t first) :
    _closure(closure), _base((uintptr_t)base), _first(first), _slots(bits, count), _valid(true) {}

  void do_oop(narrowOop* p) override {
    const uintptr_t offset = (uintptr_t)p - _base;
    const size_t index = offset / sizeof(narrowOop);
    if (index < _slots.size() && offset % sizeof(narrowOop) == 0) {
      _slots.set_bit(index);
      // Record even null slots, but apply the same value filter as on
      // subsequent scans before calling the marking or updating closure.
      narrowOop value = RawAccess<>::oop_load(p);
      if ((uintptr_t)value < _first) {
        return;
      }
    } else {
      _valid = false;
    }
    _closure->do_oop(p);
  }

  void do_oop(oop* p) override {
    _valid = false;
    _closure->do_oop(p);
  }

  bool valid() const { return _valid; }
};

#if defined(__linux__) && defined(__x86_64__) && defined(__clang__)
// Only load reference slots, including in the partially occupied last bitmap
// word. The image is fixed and this worker owns the region at the safepoint.
// Test 16 unsigned compressed references at once, in the same order as the
// scalar walk. The closure still receives the original slot for every root.
__attribute__((target("avx512f")))
static void scan_image_slots_avx512(narrowOop* base, const uintx* slots, size_t words,
                                    uint32_t first, OopClosure* closure, const uint8_t* unchanged) {
  using Lanes = int __attribute__((vector_size(64)));
  const Lanes threshold = Lanes{} + (int)first;
  const size_t words_per_page = 4096 / (BitsPerWord * sizeof(narrowOop));
  for (size_t w = 0; w < words; w++) {
    if (unchanged != nullptr && unchanged[w / words_per_page]) {
      if (!ShenandoahVerify) {
        w |= words_per_page - 1;
        continue;
      }
      // Verification reads every excluded slot, including partial pages.
      for (uintx bits = slots[w]; bits != 0; bits &= bits - 1) {
        narrowOop* slot = base + w * BitsPerWord + count_trailing_zeros(bits);
        narrowOop value = RawAccess<>::oop_load(slot);
        guarantee((uintptr_t)value < first, "page classifier missed a live root");
      }
      continue;
    }
    const uintx bits = slots[w];
    if (bits == 0) {
      continue;
    }
    narrowOop* block = base + w * BitsPerWord;
    uintx roots = 0;
    for (int lane = 0; lane < BitsPerWord; lane += 16) {
      const uint16_t mask = (uint16_t)(bits >> lane);
      const Lanes values = __builtin_ia32_loaddqusi512_mask((const int*)(block + lane), Lanes{}, mask);
      // Predicate 5 is unsigned greater than or equal.
      roots |= (uintx)__builtin_ia32_ucmpd512_mask(values, threshold, 5, mask) << lane;
    }
    for (; roots != 0; roots &= roots - 1) {
      closure->do_oop(block + count_trailing_zeros(roots));
    }
  }
}
#endif

#if defined(__linux__) && defined(__x86_64__) && defined(__clang__)
// Optional read-only records from ShenandoahImageHeapSlots. Older images
// and regions needing special iteration use the runtime recorder instead.
extern "C" const uintx __svm_shenandoah_slots[] __attribute__((weak, visibility("hidden")));
extern "C" const uintx __svm_shenandoah_slots_end[] __attribute__((weak, visibility("hidden")));

static const uintx* image_region_slots(ShenandoahHeapRegion* region) {
  const uintptr_t start = (uintptr_t)__svm_shenandoah_slots;
  const uintptr_t end = (uintptr_t)__svm_shenandoah_slots_end;
  if (start == 0 || end <= start) {
    return nullptr;
  }
  const size_t size = ShenandoahHeapRegion::region_size_bytes();
  const size_t stride = sizeof(uintx) + size / sizeof(narrowOop) / BitsPerByte;
  const uintptr_t offset = (uintptr_t)region->bottom() - (uintptr_t)SVMIsolateData::_open_image_heap_start_addr;
  const size_t index = offset / size;
  if (offset % size != 0 || index >= (end - start) / stride || end - start != SVMGlobalData::_open_image_heap_regions * stride) {
    return nullptr;
  }
  const uintx* record = (const uintx*)(start + index * stride);
  return record[0] != 0 && record[0] == region->used() ? record + 1 : nullptr;
}
#endif

// Only used by non-generational scans at safepoints. The region iterator
// assigns a region to exactly one worker, including when creating its map.
bool ShenandoahHeapRegion::try_scan_image_roots(OopClosure* closure, const uint8_t* unchanged) {
  assert(is_open_image_heap() && !is_humongous() && UseCompressedOops, "invalid region");
  assert(SafepointSynchronize::is_at_safepoint(), "image root scan must be STW");
  // Encoding order is null, metaspace, image, then collected heap (see
  // svmToShenandoahGC). The first three never move or need marking. Compare the raw
  // offset so only potential roots require a virtual call and decoding.
  const uintptr_t first = ((uintptr_t)SVMIsolateData::_open_image_heap_end_addr -
                           (uintptr_t)CompressedOops::base()) >> CompressedOops::shift();
  const size_t count = used() / sizeof(narrowOop);
  const size_t words = BitMap::calc_size_in_words(count);
  const size_t object_positions = used() / HeapWordSize;
  const uintx* embedded = nullptr;
#if defined(__linux__) && defined(__x86_64__) && defined(__clang__)
  embedded = image_region_slots(this);
#endif
  if (!_image_slots_attempted && (embedded == nullptr || ShenandoahVerify)) {
    _image_slots_attempted = true;
    if (words == 0) {
      return false;
    }
    const size_t total = words + BitMap::calc_size_in_words(object_positions);
    uintx* bits = NEW_C_HEAP_ARRAY_RETURN_NULL(uintx, total, mtGC);
    if (bits == nullptr) {
      // Retry verification before using an embedded map after an allocation failure.
      _image_slots_attempted = embedded == nullptr;
      return false;
    }
    memset(bits, 0, total * sizeof(uintx));
    ShenandoahImageSlotRecorder recorder(closure, bottom(), bits, count, first);
    BitMapView special(bits + words, object_positions);
    for (HeapWord* addr = bottom(); addr < top(); ) {
      oop obj = cast_to_oop(addr);
      // ShenandoahReferenceProcessor::discover_reference always declines
      // image references. Like the ordinary iterator on failed discovery,
      // the recorder visits both referent and discovered, plus subclass
      // fields. Stack chunks and PODs still need their own iterators.
      const Klass::KlassKind kind = obj->klass()->kind();
      if (kind == Klass::InstanceKlassKind || kind == Klass::InstanceRefKlassKind ||
          kind == Klass::ObjArrayKlassKind || kind == Klass::TypeArrayKlassKind) {
        addr += obj->oop_iterate_size(&recorder);
      } else {
        special.set_bit(pointer_delta(addr, bottom()));
        addr += obj->oop_iterate_size(closure);
      }
    }
    if (embedded != nullptr) {
      // Verify all slots including nulls, before using the map for repeat scans.
      guarantee(recorder.valid() && memcmp(embedded, bits, words * sizeof(uintx)) == 0,
                "build-time image reference slots differ from runtime layout");
      for (size_t i = words; i < total; i++) {
        guarantee(bits[i] == 0, "embedded slot map cannot cover special objects");
      }
      log_info(gc)("Verified embedded image slots for region %zu", index());
      FREE_C_HEAP_ARRAY(uintx, bits);
    } else if (recorder.valid()) {
      _image_slots = bits;
    } else {
      FREE_C_HEAP_ARRAY(uintx, bits);
    }
    return true;
  }
  const uintx* slots = embedded != nullptr ? embedded : _image_slots;
  if (slots == nullptr) {
    return false;
  }

  narrowOop* base = (narrowOop*)bottom();
#if defined(__linux__) && defined(__x86_64__) && defined(__clang__)
  // The vector walk compares 32-bit slots. Uncompressed builds keep full-width
  // slots under the same type and must use the scalar walk below.
  if (sizeof(narrowOop) == sizeof(uint32_t) && first <= UINT32_MAX && __builtin_cpu_supports("avx512f")) {
    if (unchanged != nullptr) {
      unchanged += ((uintptr_t)base - (uintptr_t)SVMIsolateData::_open_image_heap_start_addr) / 4096;
    }
    scan_image_slots_avx512(base, slots, words, (uint32_t)first, closure, unchanged);
  } else
#endif
  {
    // Read each bitmap word once. Unused bits in the last word are zero.
    for (size_t w = 0; w < words; w++) {
      for (uintx bits = slots[w]; bits != 0; bits &= bits - 1) {
        narrowOop* slot = base + w * BitsPerWord + count_trailing_zeros(bits);
        narrowOop value = RawAccess<>::oop_load(slot);
        if ((uintptr_t)value >= first) {
          closure->do_oop(slot);
        }
      }
    }
  }
  if (embedded != nullptr) {
    return true;
  }
  const size_t special_words = BitMap::calc_size_in_words(object_positions);
  for (size_t w = 0; w < special_words; w++) {
    for (uintx bits = _image_slots[words + w]; bits != 0; bits &= bits - 1) {
      HeapWord* addr = bottom() + w * BitsPerWord + count_trailing_zeros(bits);
      cast_to_oop(addr)->oop_iterate(closure);
    }
  }
  return true;
}

void ShenandoahHeapRegion::release_image_slots_at_shutdown() {
  if (_image_slots != nullptr) {
    FREE_C_HEAP_ARRAY(uintx, _image_slots);
    _image_slots = nullptr;
  }
}

void ShenandoahOpenImageHeapRoots::oops_do(OopClosure* oops_cl, uint worker_id) {
  if (_semaphore.try_acquire()) {
    ShenandoahWorkerTimingsTracker timer(_phase, ShenandoahPhaseTimings::OpenImageRoots, worker_id);
    ResourceMark rm;
    ShenandoahHeapRegion* r;
    // A degenerated collection marks and updates the same fixed image
    // layout. Only collected-heap references can require either operation.
    const bool cache_slots = UseCompressedOops && !ShenandoahHeap::heap()->mode()->is_generational() &&
                             oops_cl->reference_iteration_mode() != OopClosure::DO_FIELDS_EXCEPT_REFERENT &&
                             (_phase == ShenandoahPhaseTimings::conc_mark_roots ||
                              _phase == ShenandoahPhaseTimings::degen_gc_stw_mark ||
                              _phase == ShenandoahPhaseTimings::degen_gc_update_roots);
    int i = _max_regions_per_thread;
    while (i > 0 && (r = _regions.next()) != nullptr) {
      if (r->is_open_image_heap_or_metaspace()) {
        if (!r->is_humongous_continuation() &&
            !(cache_slots && r->is_open_image_heap() && !r->is_humongous_start() &&
              r->try_scan_image_roots(oops_cl, _unchanged))) {
          HeapWord* t = r->top_acquire();
          HeapWord* obj_addr = r->bottom();
          while (obj_addr < t) {
            oop obj = cast_to_oop(obj_addr);
            obj_addr += obj->oop_iterate_size(oops_cl);
          }
        }
        i--;
#ifdef ASSERT
        Atomic::inc(&_processed_regions);
#endif
      } else {
        if (!r->is_image_heap_or_metaspace()) {
          // All the metaspace and image heap regions are at the beginning of the heap, so we can stop here.
          break;
        }
      }
    }
  }
}

ShenandoahOpenImageHeapRoots::~ShenandoahOpenImageHeapRoots() {
  if (_unchanged != nullptr) {
    FREE_C_HEAP_ARRAY(uint8_t, _unchanged);
  }
  assert(_semaphore.value == 0, "semaphore should be zero");
  assert(_processed_regions == open_image_heap_and_metaspace_regions(), "all regions should have been processed");
}

ShenandoahSVMCodeCacheRoots::ShenandoahSVMCodeCacheRoots(ShenandoahPhaseTimings::Phase phase) :
  _phase(phase),
  _table(CodeCache::code_info_table()),
  _length(_table == nullptr ? 0 : _table->length()),
  _claimed(0) {
  // The code info table can only change outside of safepoints (or during teardown).
  assert(SafepointSynchronize::is_at_safepoint() || SVMIsolateData::_during_teardown, "must be");
}

void ShenandoahSVMCodeCacheRoots::nmethods_do(NMethodClosure* nmethod_cl, uint worker_id) {
  ShenandoahWorkerTimingsTracker timer(_phase, ShenandoahPhaseTimings::CodeCacheRoots, worker_id, true /* cumulative */);
  nmethods_do(nmethod_cl);
}

void ShenandoahSVMCodeCacheRoots::nmethods_do(NMethodClosure* nmethod_cl) {
  assert(_table == CodeCache::code_info_table(), "code info table must not change");
  for (int start = Atomic::fetch_then_add(&_claimed, _chunk_size, memory_order_relaxed);
       start < _length;
       start = Atomic::fetch_then_add(&_claimed, _chunk_size, memory_order_relaxed)) {
    int end = MIN2(_length, start + _chunk_size);
    for (int i = start; i < end; i++) {
      nmethod* nm = (nmethod*)_table->word_at(i);
      if (nm != nullptr) {
        nmethod_cl->do_nmethod(nm);
      }
    }
  }
}

ShenandoahSVMRegionCodeRoots::ShenandoahSVMRegionCodeRoots(ShenandoahPhaseTimings::Phase phase, Regions regions) :
  _phase(phase),
  _regions(regions),
  _nmethod_mark_scope(),
  _iterator() {
  assert(SafepointSynchronize::is_at_safepoint(), "must be");
}

void ShenandoahSVMRegionCodeRoots::nmethods_do(NMethodClosure* nmethod_cl, uint worker_id) {
  ShenandoahWorkerTimingsTracker timer(_phase, ShenandoahPhaseTimings::CodeCacheRoots, worker_id, true /* cumulative */);
  nmethods_do(nmethod_cl);
}

// Processes every nmethod only once, even if it is a code root of several regions.
class ShenandoahSVMClaimingNMethodClosure : public NMethodClosure {
private:
  NMethodClosure* const _cl;

public:
  explicit ShenandoahSVMClaimingNMethodClosure(NMethodClosure* cl) : _cl(cl) {}

  void do_nmethod(nmethod* nm) override {
    if (nm->oops_do_try_claim()) {
      _cl->do_nmethod(nm);
    }
  }
};

void ShenandoahSVMRegionCodeRoots::nmethods_do(NMethodClosure* nmethod_cl) {
  ShenandoahSVMClaimingNMethodClosure claiming_cl(nmethod_cl);
  for (ShenandoahHeapRegion* r = _iterator.next(); r != nullptr; r = _iterator.next()) {
    bool selected = (_regions == COLLECTION_SET) ? r->is_cset() : r->is_young();
    if (selected && r->has_code_roots()) {
      r->code_roots_do(&claiming_cl);
    }
  }
}

template <class T>
void ShenandoahSVMUpdateCodeRootsClosure::GatheringOopClosure::do_oop_work(T* p) {
  _work->do_oop(p);
  T o = RawAccess<>::oop_load(p);
  if (!CompressedOops::is_null(o)) {
    oop obj = CompressedOops::decode_not_null(o);
    ShenandoahHeapRegion* r = _heap->heap_region_containing(obj);
    assert(!r->is_cset() || r->code_roots_contains(_nm), "nmethod must be a code root for objects in the collection set");
    r->add_code_root(_nm);
  }
}

void ShenandoahSVMUpdateCodeRootsClosure::GatheringOopClosure::do_oop(oop* p) {
  do_oop_work(p);
}

void ShenandoahSVMUpdateCodeRootsClosure::GatheringOopClosure::do_oop(narrowOop* p) {
  do_oop_work(p);
}

void ShenandoahSVMUpdateCodeRootsClosure::do_nmethod(nmethod* nm) {
  _oc.set_nm(nm);
  nm->oops_do(&_oc);
}
#endif // SVM

#ifndef SVM
ShenandoahCodeCacheRoots::ShenandoahCodeCacheRoots(ShenandoahPhaseTimings::Phase phase) : _phase(phase) {
}

void ShenandoahCodeCacheRoots::nmethods_do(NMethodClosure* nmethod_cl, uint worker_id) {
  ShenandoahWorkerTimingsTracker timer(_phase, ShenandoahPhaseTimings::CodeCacheRoots, worker_id);
  _coderoots_iterator.possibly_parallel_nmethods_do(nmethod_cl);
}
#endif // !SVM

ShenandoahRootProcessor::ShenandoahRootProcessor(ShenandoahPhaseTimings::Phase phase) :
  _heap(ShenandoahHeap::heap()),
  _worker_phase(phase) {
}

ShenandoahSTWRootScanner::ShenandoahSTWRootScanner(ShenandoahPhaseTimings::Phase phase) :
   ShenandoahRootProcessor(phase),
   _thread_roots(phase, ShenandoahHeap::heap()->workers()->active_workers() > 1),
#ifndef SVM
   _code_roots(phase),
   _cld_roots(phase, ShenandoahHeap::heap()->workers()->active_workers(), false /*heap iteration*/),
#else
   _open_image_heap_roots(phase, ShenandoahHeap::heap()->workers()->active_workers()),
#endif // !SVM
   _vm_roots(phase),
   _unload_classes(ShenandoahHeap::heap()->unload_classes()) {
}

#ifndef SVM
class ShenandoahConcurrentMarkThreadClosure : public ThreadClosure {
private:
  OopClosure* const _oops;

public:
  ShenandoahConcurrentMarkThreadClosure(OopClosure* oops);
  void do_thread(Thread* thread);
};

ShenandoahConcurrentMarkThreadClosure::ShenandoahConcurrentMarkThreadClosure(OopClosure* oops) :
  _oops(oops) {
}

void ShenandoahConcurrentMarkThreadClosure::do_thread(Thread* thread) {
  assert(thread->is_Java_thread(), "Must be");
  JavaThread* const jt = JavaThread::cast(thread);

  StackWatermarkSet::finish_processing(jt, _oops, StackWatermarkKind::gc);
}

ShenandoahConcurrentRootScanner::ShenandoahConcurrentRootScanner(uint n_workers,
                                                                 ShenandoahPhaseTimings::Phase phase) :
   ShenandoahRootProcessor(phase),
   _java_threads(phase, n_workers),
  _vm_roots(phase),
  _cld_roots(phase, n_workers, false /*heap iteration*/),
  _codecache_snapshot(nullptr),
  _phase(phase) {
  if (!ShenandoahHeap::heap()->unload_classes()) {
    MutexLocker locker(CodeCache_lock, Mutex::_no_safepoint_check_flag);
    _codecache_snapshot = ShenandoahCodeRoots::table()->snapshot_for_iteration();
  }
  update_tlab_stats();
  assert(!ShenandoahHeap::heap()->has_forwarded_objects(), "Not expecting forwarded pointers during concurrent marking");
}

ShenandoahConcurrentRootScanner::~ShenandoahConcurrentRootScanner() {
  if (!ShenandoahHeap::heap()->unload_classes()) {
    MonitorLocker locker(CodeCache_lock, Mutex::_no_safepoint_check_flag);
    ShenandoahCodeRoots::table()->finish_iteration(_codecache_snapshot);
    locker.notify_all();
  }
}

void ShenandoahConcurrentRootScanner::roots_do(OopClosure* oops, uint worker_id) {
  ShenandoahHeap* const heap = ShenandoahHeap::heap();
  CLDToOopClosure clds_cl(oops, ClassLoaderData::_claim_strong);

  // Process light-weight/limited parallel roots then
  _vm_roots.oops_do(oops, worker_id);

  if (heap->unload_classes()) {
    _cld_roots.always_strong_cld_do(&clds_cl, worker_id);
  } else {
    _cld_roots.cld_do(&clds_cl, worker_id);

    {
      ShenandoahWorkerTimingsTracker timer(_phase, ShenandoahPhaseTimings::CodeCacheRoots, worker_id);
      NMethodToOopClosure nmethods(oops, !NMethodToOopClosure::FixRelocations);
      _codecache_snapshot->parallel_nmethods_do(&nmethods);
    }
  }

  // Process heavy-weight/fully parallel roots the last
  ShenandoahConcurrentMarkThreadClosure thr_cl(oops);
  _java_threads.threads_do(&thr_cl, worker_id);
}

void ShenandoahConcurrentRootScanner::update_tlab_stats() {
  if (UseTLAB) {
    ThreadLocalAllocStats total;
    for (uint i = 0; i < _java_threads.length(); i ++) {
      Thread* thr = _java_threads.thread_at(i);
      if (thr->is_Java_thread()) {
        ShenandoahStackWatermark* wm = StackWatermarkSet::get<ShenandoahStackWatermark>(JavaThread::cast(thr), StackWatermarkKind::gc);
        total.update(wm->stats());
      }
    }
    total.publish();
  }
}
#endif // !SVM

ShenandoahRootUpdater::ShenandoahRootUpdater(uint n_workers, ShenandoahPhaseTimings::Phase phase) :
  ShenandoahRootProcessor(phase),
  _vm_roots(phase),
#ifndef SVM
  _cld_roots(phase, n_workers, false /*heap iteration*/),
#endif // !SVM
  _thread_roots(phase, n_workers > 1),
#ifndef SVM
  _weak_roots(phase),
  _code_roots(phase) {
#else
  _open_image_heap_roots(phase, n_workers),
  _code_roots(phase, ShenandoahSVMRegionCodeRoots::COLLECTION_SET),
  _weak_roots(phase) {
#endif // !SVM
}

ShenandoahRootAdjuster::ShenandoahRootAdjuster(uint n_workers, ShenandoahPhaseTimings::Phase phase) :
  ShenandoahRootProcessor(phase),
  _vm_roots(phase),
#ifndef SVM
  _cld_roots(phase, n_workers, false /*heap iteration*/),
#endif // !SVM
  _thread_roots(phase, n_workers > 1),
#ifndef SVM
  _weak_roots(phase),
  _code_roots(phase) {
#else
  _open_image_heap_roots(phase, n_workers),
  _code_cache_roots(phase),
  _weak_roots(phase) {
#endif // !SVM
  assert(ShenandoahHeap::heap()->is_full_gc_in_progress(), "Full GC only");
}

void ShenandoahRootAdjuster::roots_do(uint worker_id, OopClosure* oops) {
#ifndef SVM
  NMethodToOopClosure code_blob_cl(oops, NMethodToOopClosure::FixRelocations);
  ShenandoahNMethodAndDisarmClosure nmethods_and_disarm_Cl(oops);
  NMethodToOopClosure* adjust_code_closure = ShenandoahCodeRoots::use_nmethod_barriers_for_mark() ?
                                             static_cast<NMethodToOopClosure*>(&nmethods_and_disarm_Cl) :
                                             static_cast<NMethodToOopClosure*>(&code_blob_cl);
  CLDToOopClosure adjust_cld_closure(oops, ClassLoaderData::_claim_strong);
#endif // !SVM

  // Process light-weight/limited parallel roots then
  _vm_roots.oops_do(oops, worker_id);
  _weak_roots.oops_do<OopClosure>(oops, worker_id);
  NOT_SVM(_cld_roots.cld_do(&adjust_cld_closure, worker_id);)

  // Process heavy-weight/fully parallel roots the last
  NOT_SVM(_code_roots.nmethods_do(adjust_code_closure, worker_id);)
  _thread_roots.oops_do(oops, nullptr, worker_id);
#ifdef SVM
  _open_image_heap_roots.oops_do(oops, worker_id);
  // Also adjusts the object fields of the nmethods that will be freed at the end of this full GC.
  NMethodToOopClosure adjust_code_closure(oops, !NMethodToOopClosure::FixRelocations);
  _code_cache_roots.nmethods_do(&adjust_code_closure, worker_id);
#endif // SVM
}

ShenandoahHeapIterationRootScanner::ShenandoahHeapIterationRootScanner(uint n_workers) :
  ShenandoahRootProcessor(ShenandoahPhaseTimings::heap_iteration_roots),
  _thread_roots(ShenandoahPhaseTimings::heap_iteration_roots, false /*is par*/),
  _vm_roots(ShenandoahPhaseTimings::heap_iteration_roots),
#ifndef SVM
  _cld_roots(ShenandoahPhaseTimings::heap_iteration_roots, n_workers, true /*heap iteration*/),
  _weak_roots(ShenandoahPhaseTimings::heap_iteration_roots),
  _code_roots(ShenandoahPhaseTimings::heap_iteration_roots) {
#else
  _open_image_heap_roots(ShenandoahPhaseTimings::heap_iteration_roots, 1),
  _code_cache_roots(ShenandoahPhaseTimings::heap_iteration_roots),
  _weak_roots(ShenandoahPhaseTimings::heap_iteration_roots) {
#endif // !SVM
}

#ifndef SVM
class ShenandoahMarkNMethodClosure : public NMethodClosure {
private:
  OopClosure* const _oops;
  BarrierSetNMethod* const _bs_nm;

public:
  ShenandoahMarkNMethodClosure(OopClosure* oops) :
    _oops(oops),
    _bs_nm(BarrierSet::barrier_set()->barrier_set_nmethod()) {}

  virtual void do_nmethod(nmethod* nm) {
    assert(nm != nullptr, "Sanity");
    if (_bs_nm != nullptr) {
      // Make sure it only sees to-space objects
      _bs_nm->nmethod_entry_barrier(nm);
    }
    ShenandoahNMethod* const snm = ShenandoahNMethod::gc_data(nm);
    assert(snm != nullptr, "Sanity");
    snm->oops_do(_oops, false /*fix_relocations*/);
  }
};
#endif // !SVM

void ShenandoahHeapIterationRootScanner::roots_do(OopClosure* oops) {
  // Must use _claim_other to avoid interfering with concurrent CLDG iteration
#ifndef SVM
  CLDToOopClosure clds(oops, ClassLoaderData::_claim_other);
  ShenandoahMarkNMethodClosure code(oops);
#endif // !SVM
  ShenandoahParallelOopsDoThreadClosure tc_cl(oops, NOT_SVM(&code) SVM_ONLY(nullptr), nullptr);

  ResourceMark rm;

  // Process light-weight/limited parallel roots then
  _vm_roots.oops_do(oops, 0);
  _weak_roots.oops_do<OopClosure>(oops, 0);
#ifndef SVM
  _cld_roots.cld_do(&clds, 0);

  // Process heavy-weight/fully parallel roots the last
  _code_roots.nmethods_do(&code, 0);
#else
  _thread_roots.threads_do(&tc_cl, 0);
  _open_image_heap_roots.oops_do(oops, 0);
  NMethodToOopClosure code(oops, !NMethodToOopClosure::FixRelocations);
  _code_cache_roots.nmethods_do(&code, 0);
#endif // !SVM
}

} // namespace svm_gc
