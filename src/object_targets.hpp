// Copyright (C) 2008 - 2027 Execute Software. All rights reserved.
// SPDX-License-Identifier: MIT
#pragma once

#include "source_target.hpp"
#include <ostream>

namespace ny {

// A profile fixes both conditional source selection and object ABI. It makes
// no claim about the presence of a foreign linker, runtime or signing tools.
struct object_target {
  source_target source;
  const char *triple;
  const char *format;
  bool freestanding = false;

  constexpr bool available() const {
#ifdef NY_HAS_LLVM
#if defined(NIL_LLVM_X86)
    if (source.arch == "x86_64") return true;
#endif
#if defined(NIL_LLVM_AARCH64)
    if (source.arch == "arm64") return true;
#endif
    return source.arch == compiler_target.arch;
#else
    return false;
#endif
  }
};

inline constexpr object_target object_targets[] = {
    {{"android", "arm64"}, "aarch64-linux-android29", "ELF"},
    {{"android", "x86_64"}, "x86_64-linux-android29", "ELF"},
    {{"anomalous", "x86_64"}, "x86_64-unknown-none-elf", "ELF", true},
    {{"ios", "arm64"}, "arm64-apple-ios15.0.0", "Mach-O"},
    {{"ios", "x86_64"}, "x86_64-apple-ios15.0.0-simulator", "Mach-O"},
    {{"ios-simulator", "arm64"}, "arm64-apple-ios15.0.0-simulator", "Mach-O"},
    {{"ios-simulator", "x86_64"}, "x86_64-apple-ios15.0.0-simulator", "Mach-O"},
    {{"linux", "arm64"}, "aarch64-unknown-linux-gnu", "ELF"},
    {{"linux", "x86_64"}, "x86_64-unknown-linux-gnu", "ELF"},
    {{"macos", "arm64"}, "arm64-apple-macosx11.0.0", "Mach-O"},
    {{"macos", "x86_64"}, "x86_64-apple-macosx11.0.0", "Mach-O"},
    {{"windows-gnu", "x86_64"}, "x86_64-w64-windows-gnu", "COFF"},
    {{"windows", "arm64"}, "aarch64-pc-windows-msvc", "COFF"},
    {{"windows", "x86_64"}, "x86_64-pc-windows-msvc", "COFF"},
};

inline const object_target *find_object_target(source_target requested) {
  for (const auto &profile : object_targets)
    if (profile.source.platform == requested.platform && profile.source.arch == requested.arch)
      return &profile;
  return nullptr;
}

inline void list_object_targets(std::ostream &out) {
  out << R"({"schema":"nil.targets.v1","host":")" << compiler_target.platform
      << '/' << compiler_target.arch << R"(","targets":[)";
  bool first = true;
  for (const auto &p : object_targets) {
    if (!first) out << ',';
    first = false;
    out << R"({"name":")" << p.source.platform << '/' << p.source.arch
        << R"(","triple":")" << p.triple << R"(","format":")" << p.format
        << R"(","entry":")" << (p.freestanding ? "__ny_entry" : "main")
        << R"(","object":)" << (p.available() ? "true" : "false") << '}';
  }
  out << "]}\n";
}
} // namespace ny
