/*
 * This code is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 only, as
 * published by the Free Software Foundation.  Oracle designates this
 * particular file as subject to the "Classpath" exception as provided
 * by Oracle in the LICENSE file that accompanied this code.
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
 */

#include "gc/shenandoah/shenandoahRootProcessor.hpp"
#include "svmGlobalData.hpp"

#if defined(__linux__) && defined(__x86_64__) && defined(__clang__) && __has_include(<linux/fs.h>) && __has_include(<sys/sysmacros.h>)
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#if defined(PAGEMAP_SCAN) && defined(PROCMAP_QUERY)
#define SVM_IMAGE_PAGE_SCAN
#endif
#endif

namespace svm_gc {

#ifdef SVM_IMAGE_PAGE_SCAN
// Native Image's initial image heap. A missing template, a shared library or
// an anonymous copy must fall back to the ordinary slot walk.
extern "C" const char __svm_shenandoah_image_template[] __attribute__((weak, visibility("hidden")));

static bool image_mapping(int fd, uintptr_t addr, const struct stat& file, procmap_query* q) {
  q->size = sizeof(*q);
  q->query_addr = addr;
  q->query_flags = PROCMAP_QUERY_FILE_BACKED_VMA | PROCMAP_QUERY_VMA_READABLE;
  return ::ioctl(fd, PROCMAP_QUERY, q) == 0 &&
         q->vma_start <= addr && addr < q->vma_end && q->vma_page_size == 4096 &&
         (q->vma_flags & PROCMAP_QUERY_VMA_SHARED) == 0 &&
         q->inode != 0 && q->inode == file.st_ino &&
         q->dev_major == major(file.st_dev) && q->dev_minor == minor(file.st_dev) &&
         q->vma_offset <= UINT64_MAX - (addr - q->vma_start);
}

static size_t private_image_extent(uintptr_t start, size_t bytes) {
  const uintptr_t original = (uintptr_t)__svm_shenandoah_image_template;
  const uintptr_t closed = (uintptr_t)SVMIsolateData::_closed_image_heap_start_addr;
  struct stat file;
  if (original == 0 || start < closed || original > UINTPTR_MAX - (start - closed) || ::stat("/proc/self/exe", &file) != 0) {
    return 0;
  }
  const uintptr_t source = original + (start - closed);
  const int fd = ::open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return 0;
  }
  procmap_query src = {};
  procmap_query dst = {};
  const bool same = image_mapping(fd, source, file, &src) && image_mapping(fd, start, file, &dst) &&
                    (dst.vma_flags & PROCMAP_QUERY_VMA_WRITABLE) != 0 &&
                    src.vma_offset + (source - src.vma_start) == dst.vma_offset + (start - dst.vma_start);
  ::close(fd);
  if (!same) {
    return 0;
  }
  // The last region can extend past the file mapping. Never exclude a
  // partial page, nor pages across either mapping's boundary.
  return MIN3(bytes, (size_t)(dst.vma_end - start), (size_t)(src.vma_end - source)) & ~(size_t)4095;
}

static bool unchanged_pages(uintptr_t start, size_t bytes, uint8_t* pages) {
  const int fd = ::open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  const size_t max_runs = 384;
  page_region* runs = NEW_C_HEAP_ARRAY_RETURN_NULL(page_region, max_runs, mtGC);
  if (runs == nullptr) {
    ::close(fd);
    return false;
  }
  // Only present, ordinary file pages can still have their initial
  // contents. Any write to the isolate's private image faults in a copy.
  const uint64_t match = PAGE_IS_FILE | PAGE_IS_PRESENT;
  pm_scan_arg query = {};
  query.size = sizeof(query);
  query.start = start;
  query.end = start + bytes;
  query.vec = (uintptr_t)runs;
  query.vec_len = max_runs;
  query.category_mask = match;
  query.return_mask = match | PAGE_IS_HUGE | PAGE_IS_SWAPPED | PAGE_IS_PFNZERO;
  const int count = ::ioctl(fd, PAGEMAP_SCAN, &query);
  ::close(fd);

  bool valid = count > 0 && (size_t)count <= max_runs && query.walk_end == start + bytes;
  uintptr_t previous = start;
  size_t skipped = 0;
  for (int i = 0; valid && i < count; i++) {
    const page_region& run = runs[i];
    if (run.start < previous || run.end <= run.start || run.end > start + bytes || ((run.start | run.end) & 4095) != 0) {
      valid = false;
      break;
    }
    previous = run.end;
    if (run.categories == match) {
      const size_t n = (run.end - run.start) / 4096;
      memset(pages + (run.start - start) / 4096, 1, n);
      skipped += n;
    }
  }
  FREE_C_HEAP_ARRAY(page_region, runs);
  if (valid && ShenandoahVerify) {
    log_info(gc)("Verified image mapping, %zu of %zu pages file-backed", skipped, bytes / 4096);
  }
  return valid && skipped != 0;
}
#endif // SVM_IMAGE_PAGE_SCAN

uint8_t* ShenandoahOpenImageHeapRoots::snapshot_image_pages() {
#ifdef SVM_IMAGE_PAGE_SCAN
  if (!__builtin_cpu_supports("avx512f") || !SafepointSynchronize::is_at_safepoint()) {
    return nullptr;
  }
  const uintptr_t start = (uintptr_t)SVMIsolateData::_open_image_heap_start_addr;
  const size_t bytes = (uintptr_t)SVMIsolateData::_open_image_heap_end_addr - start;
  if (bytes == 0 || bytes > 128 * M || ((start | bytes) & 4095) != 0) {
    return nullptr;
  }
  const size_t extent = private_image_extent(start, bytes);
  if (extent != 0) {
    uint8_t* pages = NEW_C_HEAP_ARRAY_RETURN_NULL(uint8_t, bytes / 4096, mtGC);
    if (pages != nullptr) {
      memset(pages, 0, bytes / 4096);
      if (unchanged_pages(start, extent, pages)) {
        return pages;
      }
      FREE_C_HEAP_ARRAY(uint8_t, pages);
    }
  }
#endif // SVM_IMAGE_PAGE_SCAN
  return nullptr;
}

} // namespace svm_gc
