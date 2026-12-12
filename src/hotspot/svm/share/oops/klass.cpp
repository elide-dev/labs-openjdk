/*
 * Copyright (c) 1997, 2025, Oracle and/or its affiliates. All rights reserved.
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

#include "cds/archiveHeapLoader.hpp"
#include "cds/cdsConfig.hpp"
#include "cds/heapShared.hpp"
#include "classfile/classLoader.hpp"
#include "classfile/classLoaderData.inline.hpp"
#include "classfile/classLoaderDataGraph.inline.hpp"
#include "classfile/javaClasses.inline.hpp"
#include "classfile/moduleEntry.hpp"
#include "classfile/systemDictionary.hpp"
#include "classfile/systemDictionaryShared.hpp"
#include "classfile/vmClasses.hpp"
#include "classfile/vmSymbols.hpp"
#include "gc/shared/collectedHeap.inline.hpp"
#include "jvm_io.h"
#include "logging/log.hpp"
#include "memory/metadataFactory.hpp"
#include "memory/metaspaceClosure.hpp"
#include "memory/oopFactory.hpp"
#include "memory/resourceArea.hpp"
#include "memory/universe.hpp"
#include "oops/compressedKlass.inline.hpp"
#include "oops/compressedOops.inline.hpp"
#include "oops/instanceKlass.hpp"
#include "oops/klass.inline.hpp"
#include "oops/objArrayKlass.hpp"
#include "oops/oop.inline.hpp"
#include "oops/oopHandle.inline.hpp"
#include "prims/jvmtiExport.hpp"
#include "runtime/atomic.hpp"
#include "runtime/handles.inline.hpp"
#include "runtime/perfData.hpp"
#include "utilities/macros.hpp"
#include "utilities/powerOfTwo.hpp"
#include "utilities/rotate_bits.hpp"
#include "utilities/stack.inline.hpp"
#ifdef SVM
#include "svmImageHeap.hpp"
#include "svmMetaspace.hpp"
#endif // SVM


namespace svm_gc {

bool Klass::is_klass() const {
  return (SVMImageHeap::is_closed_image_heap_object((oop)this) || SVMMetaspace::metaspace()->is_in_allocated_memory(this)) &&
         ((oop)this)->klass_without_asserts() == Universe::_dynamic_hub_klass;
}

juint load_jshort_as_juint(const Klass* base, int offset) {
  jshort value = RawAccess<>::load_at((oop)base, offset);
  return ((juint)value) & 0xffff;
}

jint load_jint(const Klass* base, int offset) {
  return RawAccess<>::load_at((oop)base, offset);
}

jshort load_jshort(const Klass* base, int offset) {
  return RawAccess<>::load_at((oop)base, offset);
}

oop load_oop(const Klass* base, int offset) {
  return RawAccess<>::oop_load_at((oop)base, offset);
}

jbyte load_jbyte(const Klass* base, int offset) {
  return RawAccess<>::load_at((oop)base, offset);
}

// Type-check discriminators in DynamicHub.typeIDDepth (open type world).
static const jshort INTERFACE_ARRAY_TYPE_ID_DEPTH = -2;

// Checks whether checked_hub implements the interface with the given ID. Mirrors
// OpenTypeWorldSnippets.interfaceTypeCheckHelper (hashed or iterative check).
static bool open_type_world_implements_interface(const Klass* checked_hub, uint32_t interface_id) {
  if (SVMGlobalData::_use_interface_hashing && interface_id <= SVMGlobalData::_interface_hashing_max_id) {
    // perform interface hashing check
    uint32_t hash_param = static_cast<uint32_t>(load_jint(checked_hub, SVMGlobalData::_offsets._dynamicHub._open_type_world_interface_hash_param));
    uint32_t hash;
    if (SVMGlobalData::_use_pext_interface_hashing) {
      // Portable PEXT: pack the selected interface-ID bits in increasing bit order.
      // Do not require the native collector library's host to support BMI2.
      hash = 0;
      uint32_t output_bit = 1;
      for (uint32_t mask = hash_param; mask != 0; mask &= mask - 1) {
        uint32_t selected_bit = mask & (0u - mask);
        if ((interface_id & selected_bit) != 0) {
          hash |= output_bit;
        }
        output_bit <<= 1;
      }
    } else {
      int shift = hash_param >> DynamicHubHashingShiftOffset;
      hash = (interface_id >> shift) & hash_param;
    }
    typeArrayOop hash_table = (typeArrayOop)load_oop(checked_hub, SVMGlobalData::_offsets._dynamicHub._open_type_world_interface_hash_table);
    jlong hash_table_entry = hash_table->long_at(hash);
    return static_cast<uint32_t>(hash_table_entry) == interface_id;
  } else {
    // perform iterative interface check
    jshort checked_num_class_types = load_jshort(checked_hub, SVMGlobalData::_offsets._dynamicHub._open_type_world_num_class_types);
    jshort checked_num_iterable_interface_types = load_jshort(checked_hub, SVMGlobalData::_offsets._dynamicHub._open_type_world_num_iterable_interface_types);
    typeArrayOop checked_interface_ids = (typeArrayOop)load_oop(checked_hub, SVMGlobalData::_offsets._dynamicHub._open_type_world_type_check_slots);

    for (int i = 0; i < checked_num_iterable_interface_types; i++) {
      jint checked_interface_id = checked_interface_ids->int_at(checked_num_class_types + (i * 2));
      if (static_cast<uint32_t>(checked_interface_id) == interface_id) {
        return true;
      }
    }
    return false;
  }
}

static int array_dimensions(const Klass* hub) {
  return ((int)load_jbyte(hub, SVMGlobalData::_offsets._dynamicHub._array_dimensions)) & 0xff;
}

static const Klass* array_elemental_hub(const Klass* hub) {
  return (const Klass*)(oopDesc*)load_oop(hub, SVMGlobalData::_offsets._dynamicHub._array_elemental_type);
}

// type == this, checkedHub == other
bool Klass::is_subtype_of(const Klass* other) const {
  if (SVMGlobalData::_closed_type_world) {
    juint type_check_start = load_jshort_as_juint(this, SVMGlobalData::_offsets._dynamicHub._closed_type_world_type_check_start);
    juint type_check_range = load_jshort_as_juint(this, SVMGlobalData::_offsets._dynamicHub._closed_type_world_type_check_range);
    juint type_check_slot = load_jshort_as_juint(this, SVMGlobalData::_offsets._dynamicHub._closed_type_world_type_check_slot) * 2;

    juint checked_type_id = load_jshort_as_juint(other, SVMGlobalData::_offsets._hybrid_layout._closed_type_world_type_check_slots + type_check_slot);
    return checked_type_id - type_check_start < type_check_range;
  } else {
    // open type world
    jshort type_id_depth = load_jshort(this, SVMGlobalData::_offsets._dynamicHub._open_type_world_type_id_depth);
    if (type_id_depth >= 0) {
      // perform class check
      jshort checked_num_class_types = load_jshort(other, SVMGlobalData::_offsets._dynamicHub._open_type_world_num_class_types);
      if (type_id_depth >= checked_num_class_types) {
        return false;
      }
      jint type_id = load_jint(this, SVMGlobalData::_offsets._dynamicHub._open_type_world_type_id);
      typeArrayOop checked_type_ids = (typeArrayOop)load_oop(other, SVMGlobalData::_offsets._dynamicHub._open_type_world_type_check_slots);
      jint checked_class_id = checked_type_ids->int_at(type_id_depth);
      return checked_class_id == type_id;
    }

    // Mirrors OpenTypeWorldSnippets.dynamicInterfaceTypeCheck (GR-81334): an array whose
    // elemental type is an interface is checked structurally. Equal array ranks reduce to a
    // check of the elemental types. With a higher source rank, the source's remaining component
    // is an array, which implements only Cloneable and Serializable; every array implements
    // exactly these, so the check is whether the source array itself implements the target's
    // elemental interface.
    const Klass* interface_type = this;
    const Klass* source = other;
    if (type_id_depth == INTERFACE_ARRAY_TYPE_ID_DEPTH) {
      interface_type = array_elemental_hub(this);
      int target_dimensions = array_dimensions(this);
      int source_dimensions = array_dimensions(other);
      uint32_t elemental_interface_id = static_cast<uint32_t>(load_jint(interface_type, SVMGlobalData::_offsets._dynamicHub._open_type_world_interface_id));
      if (source_dimensions != target_dimensions) {
        return source_dimensions > target_dimensions && open_type_world_implements_interface(other, elemental_interface_id);
      }
      source = array_elemental_hub(other);
    }
    uint32_t interface_id = static_cast<uint32_t>(load_jint(interface_type, SVMGlobalData::_offsets._dynamicHub._open_type_world_interface_id));
    return open_type_world_implements_interface(source, interface_id);
  }
}

// Printing

// NOTE (chaeubl): replaces the inherited method Metadata::print_value_on(...)
void Klass::print_value_on(outputStream* st) const {
  st->print_cr("%s", internal_name());
}

#define BULLET  " - "

// Caller needs ResourceMark
void Klass::oop_print_on(oop obj, outputStream* st) {
  // print title
  st->print_cr("%s ", internal_name());
  obj->print_address_on(st);

  // print class
  st->print(BULLET"klass: ");
  obj->klass()->print_value_on(st);
  st->cr();
}


const char* Klass::internal_name() const {
  oop string = RawAccess<>::oop_load_at((oop)this, SVMGlobalData::_offsets._dynamicHub._name);
  return java_lang_String::as_latin1(string);
}

} // namespace svm_gc

