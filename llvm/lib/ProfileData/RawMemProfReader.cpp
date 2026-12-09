//===- RawMemProfReader.cpp - Instrumented memory profiling reader --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file contains support for reading MemProf profiling data.
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <cstdint>
#include <memory>
#include <type_traits>

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#if ParmidaMacroDSO
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#endif // ParmidaMacroDSO
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#if ParmidaMacroDSO
#include "llvm/ADT/StringSet.h"
#include "llvm/BinaryFormat/ELF.h"
#endif // ParmidaMacroDSO
#include "llvm/DebugInfo/DWARF/DWARFContext.h"
#include "llvm/DebugInfo/Symbolize/SymbolizableModule.h"
#include "llvm/DebugInfo/Symbolize/SymbolizableObjectFile.h"
#include "llvm/Object/Binary.h"
#include "llvm/Object/ELFObjectFile.h"
#include "llvm/Object/ObjectFile.h"
#include "llvm/ProfileData/InstrProf.h"
#include "llvm/ProfileData/MemProf.h"
#include "llvm/ProfileData/MemProfData.inc"
#include "llvm/ProfileData/RawMemProfReader.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Path.h"

#if ParmidaMacroDSO
// Mock only: replace this message with the custom implementation to guard.
#ifdef LLVM_CUSTOM_MEMPROF
#pragma message("LLVM_CUSTOM_MEMPROF enabled: LLVM raw MemProf reader")
#endif

#endif // ParmidaMacroDSO
#define DEBUG_TYPE "memprof"

namespace llvm {
namespace memprof {
namespace {
#if ParmidaMacroDSO
using BuildIDRef = ArrayRef<uint8_t>;

#endif // ParmidaMacroDSO
template <class T = uint64_t> inline T alignedRead(const char *Ptr) {
  static_assert(std::is_pod<T>::value, "Not a pod type.");
  assert(reinterpret_cast<size_t>(Ptr) % sizeof(T) == 0 && "Unaligned Read");
  return *reinterpret_cast<const T *>(Ptr);
}

Error checkBuffer(const MemoryBuffer &Buffer) {
  if (!RawMemProfReader::hasFormat(Buffer))
    return make_error<InstrProfError>(instrprof_error::bad_magic);

  if (Buffer.getBufferSize() == 0)
    return make_error<InstrProfError>(instrprof_error::empty_raw_profile);

  if (Buffer.getBufferSize() < sizeof(Header)) {
    return make_error<InstrProfError>(instrprof_error::truncated);
  }

  // The size of the buffer can be > header total size since we allow repeated
  // serialization of memprof profiles to the same file.
  uint64_t TotalSize = 0;
  const char *Next = Buffer.getBufferStart();
  while (Next < Buffer.getBufferEnd()) {
#if ParmidaMacroDSO
    // Bound each snapshot before using its section offsets. A file can contain
    // several snapshots, including a truncated final one.
    const uint64_t Remaining = Buffer.getBufferEnd() - Next;
    if (Remaining < sizeof(Header))
      return make_error<InstrProfError>(instrprof_error::truncated);
#endif // ParmidaMacroDSO
    auto *H = reinterpret_cast<const Header *>(Next);
#if ParmidaMacroDSO
    if (H->TotalSize < sizeof(Header) || H->TotalSize > Remaining ||
        H->SegmentOffset < sizeof(Header) ||
        H->SegmentOffset > H->MIBOffset || H->MIBOffset > H->StackOffset ||
        H->StackOffset > H->TotalSize ||
        H->MIBOffset - H->SegmentOffset < sizeof(uint64_t) ||
        H->StackOffset - H->MIBOffset < sizeof(uint64_t) ||
        H->TotalSize - H->StackOffset < sizeof(uint64_t))
      return make_error<InstrProfError>(instrprof_error::malformed,
                                       "invalid memprof section bounds");
#endif // ParmidaMacroDSO
    if (H->Version != MEMPROF_RAW_VERSION) {
      return make_error<InstrProfError>(instrprof_error::unsupported_version);
    }

    TotalSize += H->TotalSize;
    Next += H->TotalSize;
  }

  if (Buffer.getBufferSize() != TotalSize) {
    return make_error<InstrProfError>(instrprof_error::malformed);
  }
  return Error::success();
}

#if ParmidaMacroDSO
Expected<SmallVector<SegmentEntry>> readSegmentEntries(const char *Ptr,
                                                     const char *End) {
  using namespace support;
  if (End - Ptr < static_cast<ptrdiff_t>(sizeof(uint64_t)))
    return make_error<InstrProfError>(instrprof_error::truncated);
  const uint64_t Count = endian::readNext<uint64_t, little, unaligned>(Ptr);
  // Divide the available space rather than multiplying an untrusted count.
  if (Count > static_cast<uint64_t>(End - Ptr) / sizeof(SegmentEntry))
    return make_error<InstrProfError>(instrprof_error::malformed,
                                     "invalid memprof segment count");
  SmallVector<SegmentEntry> Items;
  for (uint64_t I = 0; I < Count; ++I, Ptr += sizeof(SegmentEntry)) {
    const uint64_t Start = endian::read64le(Ptr);
    const uint64_t EndAddress = endian::read64le(Ptr + 8);
    const uint64_t Offset = endian::read64le(Ptr + 16);
    const uint64_t BuildIdSize = endian::read64le(Ptr + 24);
    // Validate before copying: SegmentEntry's copy constructor uses this size.
    // Empty IDs are allowed for mappings that have no build-ID note.
    if (BuildIdSize > MEMPROF_BUILDID_MAX_SIZE)
      return make_error<InstrProfError>(instrprof_error::malformed,
                                       "invalid memprof build ID size");
    if (Start >= EndAddress || Offset > Start)
      return make_error<InstrProfError>(instrprof_error::malformed,
                                       "invalid memprof segment range");
    Items.push_back(*reinterpret_cast<const SegmentEntry *>(Ptr));
  }
  return Items;
}
#else // ParmidaMacroDSO
llvm::SmallVector<SegmentEntry> readSegmentEntries(const char *Ptr) {
  using namespace support;

  const uint64_t NumItemsToRead =
      endian::readNext<uint64_t, little, unaligned>(Ptr);
  llvm::SmallVector<SegmentEntry> Items;
  for (uint64_t I = 0; I < NumItemsToRead; I++) {
    Items.push_back(*reinterpret_cast<const SegmentEntry *>(
        Ptr + I * sizeof(SegmentEntry)));
  }
  return Items;
}
#endif // ParmidaMacroDSO

llvm::SmallVector<std::pair<uint64_t, MemInfoBlock>>
readMemInfoBlocks(const char *Ptr) {
  using namespace support;

  const uint64_t NumItemsToRead =
      endian::readNext<uint64_t, little, unaligned>(Ptr);
  llvm::SmallVector<std::pair<uint64_t, MemInfoBlock>> Items;
  for (uint64_t I = 0; I < NumItemsToRead; I++) {
    const uint64_t Id = endian::readNext<uint64_t, little, unaligned>(Ptr);
    const MemInfoBlock MIB = *reinterpret_cast<const MemInfoBlock *>(Ptr);
    Items.push_back({Id, MIB});
    // Only increment by size of MIB since readNext implicitly increments.
    Ptr += sizeof(MemInfoBlock);
  }
  return Items;
}

CallStackMap readStackInfo(const char *Ptr) {
  using namespace support;

  const uint64_t NumItemsToRead =
      endian::readNext<uint64_t, little, unaligned>(Ptr);
  CallStackMap Items;

  for (uint64_t I = 0; I < NumItemsToRead; I++) {
    const uint64_t StackId = endian::readNext<uint64_t, little, unaligned>(Ptr);
    const uint64_t NumPCs = endian::readNext<uint64_t, little, unaligned>(Ptr);

    SmallVector<uint64_t> CallStack;
    for (uint64_t J = 0; J < NumPCs; J++) {
      CallStack.push_back(endian::readNext<uint64_t, little, unaligned>(Ptr));
    }

    Items[StackId] = CallStack;
  }
  return Items;
}

// Merges the contents of stack information in \p From to \p To. Returns true if
// any stack ids observed previously map to a different set of program counter
// addresses.
bool mergeStackMap(const CallStackMap &From, CallStackMap &To) {
  for (const auto &IdStack : From) {
    auto I = To.find(IdStack.first);
    if (I == To.end()) {
      To[IdStack.first] = IdStack.second;
    } else {
      // Check that the PCs are the same (in order).
      if (IdStack.second != I->second)
        return true;
    }
  }
  return false;
}

Error report(Error E, const StringRef Context) {
  return joinErrors(createStringError(inconvertibleErrorCode(), Context),
                    std::move(E));
}

bool isRuntimePath(const StringRef Path) {
  return StringRef(llvm::sys::path::convert_to_slash(Path))
      .contains("memprof/memprof_");
}

#if ParmidaMacroDSO
template <typename ELFT>
BuildIDRef getELFBuildID(const object::ELFFile<ELFT> &Obj) {
  auto PhdrsOr = Obj.program_headers();
  if (!PhdrsOr) {
    consumeError(PhdrsOr.takeError());
    return {};
  }

  for (const auto &Phdr : *PhdrsOr) {
    if (Phdr.p_type != ELF::PT_NOTE)
      continue;

    Error Err = Error::success();
    for (auto Note : Obj.notes(Phdr, Err)) {
      if (Note.getType() == ELF::NT_GNU_BUILD_ID &&
          Note.getName() == ELF::ELF_NOTE_GNU) {
        consumeError(std::move(Err));
        return Note.getDesc();
      }
    }
    consumeError(std::move(Err));
  }
  return {};
}

BuildIDRef getBuildID(const object::ObjectFile *Obj) {
  if (auto *O = dyn_cast<object::ELFObjectFile<object::ELF32LE>>(Obj))
    return getELFBuildID(O->getELFFile());
  if (auto *O = dyn_cast<object::ELFObjectFile<object::ELF32BE>>(Obj))
    return getELFBuildID(O->getELFFile());
  if (auto *O = dyn_cast<object::ELFObjectFile<object::ELF64LE>>(Obj))
    return getELFBuildID(O->getELFFile());
  if (auto *O = dyn_cast<object::ELFObjectFile<object::ELF64BE>>(Obj))
    return getELFBuildID(O->getELFFile());
  return {};
}

#endif // ParmidaMacroDSO
std::string getBuildIdString(const SegmentEntry &Entry) {
#if ParmidaMacroDSO
#else // ParmidaMacroDSO
  constexpr size_t Size = sizeof(Entry.BuildId) / sizeof(uint8_t);
  constexpr uint8_t Zeros[Size] = {0};
#endif // ParmidaMacroDSO
  // If the build id is unset print a helpful string instead of all zeros.
#if ParmidaMacroDSO
  if (Entry.BuildIdSize == 0)
#else // ParmidaMacroDSO
  if (memcmp(Entry.BuildId, Zeros, Size) == 0)
#endif // ParmidaMacroDSO
    return "<None>";

  std::string Str;
  raw_string_ostream OS(Str);
#if ParmidaMacroDSO
  for (size_t I = 0; I < Entry.BuildIdSize; I++) {
#else // ParmidaMacroDSO
  for (size_t I = 0; I < Size; I++) {
#endif // ParmidaMacroDSO
    OS << format_hex_no_prefix(Entry.BuildId[I], 2);
  }
  return OS.str();
}
#if ParmidaMacroDSO
// This file connects raw process addresses to source-level MemProf records.
// Read the library identity emitted by LLD, separate from the GNU build ID used
// to locate the image in memory. Absence is reported to the caller as an empty
// ID; a malformed note is an error, since guessing could combine unrelated data.
Expected<SmallVector<uint8_t, 16>>
getMemProfModuleId(const object::ELF64LEFile &ElfFile) {
  auto SectionsOr = ElfFile.sections();
  if (!SectionsOr)
    return SectionsOr.takeError();

  for (const auto &Section : *SectionsOr) {
    if (Section.sh_type != ELF::SHT_NOTE)
      continue;

    Error Err = Error::success();
    for (const auto &Note : ElfFile.notes(Section, Err)) {
      if (Note.getName() != "LLVM" ||
          Note.getType() != ELF::NT_LLVM_MEMPROF_MODULE_ID)
        continue;
      // LLVM 15 requires even a successful Error to be explicitly checked.
      consumeError(std::move(Err));
      ArrayRef<uint8_t> Id = Note.getDesc();
      if (Id.size() != 16)
        return createStringError(inconvertibleErrorCode(),
                                 "invalid MemProf module ID size: %zu",
                                 Id.size());
      return SmallVector<uint8_t, 16>(Id.begin(), Id.end());
    }
    if (Err)
      return std::move(Err);
  }
  return SmallVector<uint8_t, 16>();
}
#endif // ParmidaMacroDSO
} // namespace

#if ParmidaMacroDSO
Expected<std::unique_ptr<RawMemProfReader>>
RawMemProfReader::create(const Twine &Path, StringRef ProfiledBinary,
                         bool KeepName) {
  // Preserve the old entry point while sharing all validation and processing
  // with the multi-image reader. A one-image list retains name-only GUIDs.
  return create(Path, ArrayRef<StringRef>(ProfiledBinary), KeepName);
}

Expected<std::unique_ptr<RawMemProfReader>>
// The path factory handles I/O only; the owning-buffer factory is also usable
// after llvm-profdata has inspected the input format, including stdin inputs.
RawMemProfReader::create(const Twine &Path,
                         ArrayRef<StringRef> ProfiledBinaries, bool KeepName) {
  auto BufferOr = MemoryBuffer::getFileOrSTDIN(Path);
  if (std::error_code EC = BufferOr.getError())
    return report(errorCodeToError(EC), Path.getSingleStringRef());
  return create(std::move(*BufferOr), ProfiledBinaries, KeepName);
}

Expected<std::unique_ptr<RawMemProfReader>>
RawMemProfReader::create(std::unique_ptr<MemoryBuffer> Buffer,
                         ArrayRef<StringRef> ProfiledBinaries, bool KeepName) {
  if (Error E = checkBuffer(*Buffer))
    return report(std::move(E), Buffer->getBufferIdentifier());
  if (ProfiledBinaries.empty() ||
      llvm::any_of(ProfiledBinaries,
                   [](StringRef Path) { return Path.empty(); }))
    return report(
        errorCodeToError(make_error_code(std::errc::invalid_argument)),
        "Path to profiled binary is empty!");
  // Construct only after checking the input contract. initialize owns opening
  // and matching all binaries so a partially valid image list cannot be used.
  std::unique_ptr<RawMemProfReader> Reader(new RawMemProfReader(KeepName));
  if (Error E = Reader->initialize(std::move(Buffer), ProfiledBinaries))
    return std::move(E);
  return std::move(Reader);
}
#else // ParmidaMacroDSO
Expected<std::unique_ptr<RawMemProfReader>>
RawMemProfReader::create(const Twine &Path, const StringRef ProfiledBinary,
                         bool KeepName) {
  auto BufferOr = MemoryBuffer::getFileOrSTDIN(Path);
  if (std::error_code EC = BufferOr.getError())
    return report(errorCodeToError(EC), Path.getSingleStringRef());

  std::unique_ptr<MemoryBuffer> Buffer(BufferOr.get().release());
  if (Error E = checkBuffer(*Buffer))
    return report(std::move(E), Path.getSingleStringRef());

  if (ProfiledBinary.empty())
    return report(
        errorCodeToError(make_error_code(std::errc::invalid_argument)),
        "Path to profiled binary is empty!");

  auto BinaryOr = llvm::object::createBinary(ProfiledBinary);
  if (!BinaryOr) {
    return report(BinaryOr.takeError(), ProfiledBinary);
  }

  // Use new here since constructor is private.
  std::unique_ptr<RawMemProfReader> Reader(
      new RawMemProfReader(std::move(BinaryOr.get()), KeepName));
  if (Error E = Reader->initialize(std::move(Buffer))) {
    return std::move(E);
  }
  return std::move(Reader);
}
#endif // ParmidaMacroDSO

bool RawMemProfReader::hasFormat(const StringRef Path) {
  auto BufferOr = MemoryBuffer::getFileOrSTDIN(Path);
  if (!BufferOr)
    return false;

  std::unique_ptr<MemoryBuffer> Buffer(BufferOr.get().release());
  return hasFormat(*Buffer);
}

bool RawMemProfReader::hasFormat(const MemoryBuffer &Buffer) {
  if (Buffer.getBufferSize() < sizeof(uint64_t))
    return false;
  // Aligned read to sanity check that the buffer was allocated with at least 8b
  // alignment.
  const uint64_t Magic = alignedRead(Buffer.getBufferStart());
  return Magic == MEMPROF_RAW_MAGIC_64;
}

void RawMemProfReader::printYAML(raw_ostream &OS) {
  uint64_t NumAllocFunctions = 0, NumMibInfo = 0;
  for (const auto &KV : FunctionProfileData) {
    const size_t NumAllocSites = KV.second.AllocSites.size();
    if (NumAllocSites > 0) {
      NumAllocFunctions++;
      NumMibInfo += NumAllocSites;
    }
  }

  OS << "MemprofProfile:\n";
  OS << "  Summary:\n";
  OS << "    Version: " << MEMPROF_RAW_VERSION << "\n";
  OS << "    NumSegments: " << SegmentInfo.size() << "\n";
  OS << "    NumMibInfo: " << NumMibInfo << "\n";
  OS << "    NumAllocFunctions: " << NumAllocFunctions << "\n";
  OS << "    NumStackOffsets: " << StackMap.size() << "\n";
  // Print out the segment information.
  OS << "  Segments:\n";
  for (const auto &Entry : SegmentInfo) {
    OS << "  -\n";
    OS << "    BuildId: " << getBuildIdString(Entry) << "\n";
    OS << "    Start: 0x" << llvm::utohexstr(Entry.Start) << "\n";
    OS << "    End: 0x" << llvm::utohexstr(Entry.End) << "\n";
    OS << "    Offset: 0x" << llvm::utohexstr(Entry.Offset) << "\n";
  }
  // Print out the merged contents of the profiles.
  OS << "  Records:\n";
  for (const auto &Entry : *this) {
    OS << "  -\n";
    OS << "    FunctionGUID: " << Entry.first << "\n";
    Entry.second.print(OS);
  }
}

#if ParmidaMacroDSO
Error RawMemProfReader::initialize(std::unique_ptr<MemoryBuffer> DataBuffer,
                                   ArrayRef<StringRef> ProfiledBinaries) {
  // Open each profiled binary and perform the ELF and executable-segment sanity
  // checks needed to translate runtime PCs for symbolization.
  // Two supplied images must not claim the same mapping or function namespace.
  // Duplicate checks turn ambiguous inputs into errors before records are made.
  StringSet<> SeenBuildIds;
  StringSet<> SeenModuleIds;
  // Keep historical single-binary profiles compatible. With multiple images,
  // name-only GUIDs could merge identically named functions across libraries.
  // This count selects the GUID scheme only. Opening the ELF image, reading
  // its build ID and matching its runtime mapping below are required even for
  // one profiled DSO whenever ParmidaMacroDSO is enabled.
  const bool UseModuleIds =
      llvm::count_if(ProfiledBinaries,
                     [](StringRef Path) { return !Path.empty(); }) > 1;
  for (StringRef BinaryPath : ProfiledBinaries) {
    if (BinaryPath.empty())
      continue;

    auto BinaryOr = object::createBinary(BinaryPath);
    if (!BinaryOr)
      return report(BinaryOr.takeError(), BinaryPath);

    auto Module = std::make_unique<ProfiledModule>(std::move(BinaryOr.get()));
    const StringRef FileName = Module->Binary.getBinary()->getFileName();

    auto *ElfObject =
        dyn_cast<object::ELFObjectFileBase>(Module->Binary.getBinary());
    if (!ElfObject)
      return report(make_error<StringError>(Twine("Not an ELF file: "),
                                            inconvertibleErrorCode()),
                    FileName);
    // The port supports the ELF layout used by the x86-64 MemProf runtime.
    // Validate it before accessing the program headers through that concrete API.
    auto *Elf64LEObject = dyn_cast<object::ELF64LEObjectFile>(ElfObject);
    if (!Elf64LEObject)
      return report(
          make_error<StringError>(Twine("Not a 64-bit little-endian ELF"),
                                  inconvertibleErrorCode()),
          FileName);
    const object::ELF64LEFile &ElfFile = Elf64LEObject->getELFFile();
    auto PHdrsOr = ElfFile.program_headers();
    if (!PHdrsOr)
      return report(
          make_error<StringError>(Twine("Could not read program headers: "),
                                  inconvertibleErrorCode()),
          FileName);

    // Check whether the profiled binary was built with position independent
    // code (PIC). Perform sanity checks for assumptions we rely on to simplify
    // symbolization.
    int NumExecutableSegments = 0;
    for (const auto &Phdr : *PHdrsOr) {
      if (Phdr.p_type != ELF::PT_LOAD || !(Phdr.p_flags & ELF::PF_X))
        continue;
      if (++NumExecutableSegments > 1)
        return report(
            make_error<StringError>("Expected only one executable load segment",
                                    inconvertibleErrorCode()),
            FileName);
      // Segment will always be loaded at a page boundary, expect it to be
      // aligned already. Assume 4K pagesize for the machine from which the
      // profile has been collected. This should be fine for now, in case we
      // want to support other pagesizes it can be recorded in the raw profile
      // during collection.
      Module->PreferredTextSegmentAddress = Phdr.p_vaddr;
      assert(Phdr.p_vaddr == (Phdr.p_vaddr & ~(0x1000 - 1U)) &&
             "Expect p_vaddr to always be page aligned");
    }
    if (NumExecutableSegments == 0)
      return report(make_error<StringError>(Twine("No executable load segment"),
                                            inconvertibleErrorCode()),
                    FileName);

    auto Triple = ElfObject->makeTriple();
    if (!Triple.isX86())
      return report(make_error<StringError>(Twine("Unsupported target: ") +
                                                Triple.getArchName(),
                                            inconvertibleErrorCode()),
                    FileName);

    auto *Object = cast<object::ObjectFile>(Module->Binary.getBinary());
    // Use the code-dependent build ID to match the exact image recorded by the
    // runtime. This is deliberately different from the stable ID used for GUIDs.
    BuildIDRef BinaryId = getBuildID(Object);
    if (BinaryId.empty())
      return make_error<StringError>(Twine("No build ID found in binary ") +
                                         FileName,
                                     inconvertibleErrorCode());
    std::string BuildIdString = toHex(BinaryId, /*LowerCase=*/true);
    if (!SeenBuildIds.insert(BuildIdString).second)
      return make_error<StringError>(
          Twine("Duplicate profiled binary build id: ") + BuildIdString,
          inconvertibleErrorCode());
    Module->BuildId.assign(BinaryId.begin(), BinaryId.end());

    // A multi-image profile needs the linker-emitted identity for every input.
    // Fail rather than silently reverting to colliding name-only function IDs.
    if (UseModuleIds) {
      auto ModuleIdOr = getMemProfModuleId(ElfFile);
      if (!ModuleIdOr)
        return report(ModuleIdOr.takeError(), FileName);
      if (ModuleIdOr->empty())
        return make_error<StringError>(
            Twine("No MemProf module ID found in binary ") + FileName,
            inconvertibleErrorCode());
      std::string ModuleIdString = toHex(*ModuleIdOr, /*LowerCase=*/true);
      if (!SeenModuleIds.insert(ModuleIdString).second)
        return make_error<StringError>(
            Twine("Duplicate profiled binary MemProf module id: ") +
                ModuleIdString,
            inconvertibleErrorCode());
      Module->ModuleId = std::move(*ModuleIdOr);
    }
    ProfiledModules.push_back(std::move(Module));
  }

  // Process the raw profile.
  if (Error E = readRawProfile(std::move(DataBuffer)))
    return E;

  if (Error E = setupForSymbolization())
    return E;

  // Create a symbolizer for every supplied module after its build ID has been
  // matched to the raw profile. The module keeps the binary and symbolizer
  // alive throughout frame processing.
  for (auto &Module : ProfiledModules) {
    auto *Object = cast<object::ObjectFile>(Module->Binary.getBinary());
    std::unique_ptr<DIContext> Context = DWARFContext::create(
        *Object, DWARFContext::ProcessDebugRelocations::Process);
    auto SOFOr = symbolize::SymbolizableObjectFile::create(
        Object, std::move(Context), /*UntagAddresses=*/false);
    if (!SOFOr)
      return report(SOFOr.takeError(),
                    Module->Binary.getBinary()->getFileName());
    Module->Symbolizer = std::move(SOFOr.get());
  }

  if (Error E = symbolizeAndFilterStackFrames())
    return E;

  // Symbolization is complete, so release the symbolizers and their DWARF
  // contexts before mapping the raw profile into records. This reduces peak
  // memory usage because these objects are no longer needed.
  for (auto &Module : ProfiledModules)
    Module->Symbolizer.reset();

  return mapRawProfileToRecords();
}

Error RawMemProfReader::setupForSymbolization() {
  for (auto &Module : ProfiledModules) {
    const StringRef FileName = Module->Binary.getBinary()->getFileName();

    // A build ID identifies the runtime mapping belonging to this binary. We
    // currently support one executable segment per supplied module.
    int NumMatched = 0;
    for (const auto &Entry : SegmentInfo) {
      ArrayRef<uint8_t> SegmentId(Entry.BuildId, Entry.BuildIdSize);
      if (ArrayRef<uint8_t>(Module->BuildId) != SegmentId)
        continue;
      if (++NumMatched > 1)
        return make_error<StringError>(
            Twine("Expected only one executable segment for binary ") +
                FileName,
            inconvertibleErrorCode());
      if (Entry.Start >= Entry.End)
        return make_error<StringError>("Invalid executable segment range",
                                       inconvertibleErrorCode());
      Module->ProfiledTextSegmentStart = Entry.Start;
      Module->ProfiledTextSegmentEnd = Entry.End;
    }
    if (NumMatched == 0)
      return make_error<StringError>(
          Twine("No matching executable segments found in binary ") + FileName,
          inconvertibleErrorCode());
  }

  // Frame lookup searches by range end. Reject empty or overlapping ranges
  // instead of allowing the supplied image order to decide ownership of a PC.
  std::sort(ProfiledModules.begin(), ProfiledModules.end(),
            [](const auto &LHS, const auto &RHS) {
              return LHS->ProfiledTextSegmentEnd < RHS->ProfiledTextSegmentEnd;
            });
  for (size_t I = 1; I < ProfiledModules.size(); ++I)
    if (ProfiledModules[I]->ProfiledTextSegmentStart <
        ProfiledModules[I - 1]->ProfiledTextSegmentEnd)
      return make_error<StringError>("Overlapping profiled executable segments",
                                     inconvertibleErrorCode());
  return Error::success();
}
#else // ParmidaMacroDSO
Error RawMemProfReader::initialize(std::unique_ptr<MemoryBuffer> DataBuffer) {
  const StringRef FileName = Binary.getBinary()->getFileName();

  auto *ElfObject = dyn_cast<object::ELFObjectFileBase>(Binary.getBinary());
  if (!ElfObject) {
    return report(make_error<StringError>(Twine("Not an ELF file: "),
                                          inconvertibleErrorCode()),
                  FileName);
  }

  // Check whether the profiled binary was built with position independent code
  // (PIC). For now we provide a error message until symbolization support
  // is added for pic.
  auto* Elf64LEObject = llvm::cast<llvm::object::ELF64LEObjectFile>(ElfObject);
  const llvm::object::ELF64LEFile& ElfFile = Elf64LEObject->getELFFile();
  auto PHdrsOr = ElfFile.program_headers();
  if(!PHdrsOr) 
    return report(make_error<StringError>(Twine("Could not read program headers: "),
                                          inconvertibleErrorCode()),
                  FileName);
  auto FirstLoadHeader = PHdrsOr->begin();
  while (FirstLoadHeader->p_type != llvm::ELF::PT_LOAD)
    ++FirstLoadHeader;
  if(FirstLoadHeader->p_vaddr == 0)
    return report(make_error<StringError>(Twine("Unsupported position independent code"),
                                          inconvertibleErrorCode()),
                  FileName);

  auto Triple = ElfObject->makeTriple();
  if (!Triple.isX86())
    return report(make_error<StringError>(Twine("Unsupported target: ") +
                                              Triple.getArchName(),
                                          inconvertibleErrorCode()),
                  FileName);

  auto *Object = cast<object::ObjectFile>(Binary.getBinary());
  std::unique_ptr<DIContext> Context = DWARFContext::create(
      *Object, DWARFContext::ProcessDebugRelocations::Process);

  auto SOFOr = symbolize::SymbolizableObjectFile::create(
      Object, std::move(Context), /*UntagAddresses=*/false);
  if (!SOFOr)
    return report(SOFOr.takeError(), FileName);
  Symbolizer = std::move(SOFOr.get());

  if (Error E = readRawProfile(std::move(DataBuffer)))
    return E;

  if (Error E = symbolizeAndFilterStackFrames())
    return E;

  return mapRawProfileToRecords();
}
#endif // ParmidaMacroDSO

Error RawMemProfReader::mapRawProfileToRecords() {
  // Hold a mapping from function to each callsite location we encounter within
  // it that is part of some dynamic allocation context. The location is stored
  // as a pointer to a symbolized list of inline frames.
  using LocationPtr = const llvm::SmallVector<FrameId> *;
  llvm::DenseMap<GlobalValue::GUID, llvm::SetVector<LocationPtr>>
      PerFunctionCallSites;

  // Convert the raw profile callstack data into memprof records. While doing so
  // keep track of related contexts so that we can fill these in later.
  for (const auto &Entry : CallstackProfileData) {
    const uint64_t StackId = Entry.first;

    auto It = StackMap.find(StackId);
    if (It == StackMap.end())
      return make_error<InstrProfError>(
          instrprof_error::malformed,
          "memprof callstack record does not contain id: " + Twine(StackId));

    // Construct the symbolized callstack.
    llvm::SmallVector<FrameId> Callstack;
    Callstack.reserve(It->getSecond().size());

    llvm::ArrayRef<uint64_t> Addresses = It->getSecond();
    for (size_t I = 0; I < Addresses.size(); I++) {
      const uint64_t Address = Addresses[I];
      assert(SymbolizedFrame.count(Address) > 0 &&
             "Address not found in SymbolizedFrame map");
      const SmallVector<FrameId> &Frames = SymbolizedFrame[Address];

      assert(!idToFrame(Frames.back()).IsInlineFrame &&
             "The last frame should not be inlined");

      // Record the callsites for each function. Skip the first frame of the
      // first address since it is the allocation site itself that is recorded
      // as an alloc site.
      for (size_t J = 0; J < Frames.size(); J++) {
        if (I == 0 && J == 0)
          continue;
        // We attach the entire bottom-up frame here for the callsite even
        // though we only need the frames up to and including the frame for
        // Frames[J].Function. This will enable better deduplication for
        // compression in the future.
        const GlobalValue::GUID Guid = idToFrame(Frames[J]).Function;
        PerFunctionCallSites[Guid].insert(&Frames);
      }

      // Add all the frames to the current allocation callstack.
      Callstack.append(Frames.begin(), Frames.end());
    }

    // We attach the memprof record to each function bottom-up including the
    // first non-inline frame.
    for (size_t I = 0; /*Break out using the condition below*/; I++) {
      const Frame &F = idToFrame(Callstack[I]);
      auto Result =
          FunctionProfileData.insert({F.Function, IndexedMemProfRecord()});
      IndexedMemProfRecord &Record = Result.first->second;
      Record.AllocSites.emplace_back(Callstack, Entry.second);

      if (!F.IsInlineFrame)
        break;
    }
  }

  // Fill in the related callsites per function.
  for (auto I = PerFunctionCallSites.begin(), E = PerFunctionCallSites.end();
       I != E; I++) {
    const GlobalValue::GUID Id = I->first;
    // Some functions may have only callsite data and no allocation data. Here
    // we insert a new entry for callsite data if we need to.
    auto Result = FunctionProfileData.insert({Id, IndexedMemProfRecord()});
    IndexedMemProfRecord &Record = Result.first->second;
    for (LocationPtr Loc : I->getSecond()) {
      Record.CallSites.push_back(*Loc);
    }
  }

  return Error::success();
}

#if ParmidaMacroDSO
Error RawMemProfReader::symbolizeAndFilterStackFrames() {
  // The specifier to use when symbolization is requested.
  const DILineInfoSpecifier Specifier(
      DILineInfoSpecifier::FileLineInfoKind::RawValue,
      DILineInfoSpecifier::FunctionNameKind::LinkageName);

  // For entries where all PCs in the callstack are discarded, we erase the
  // entry from the stack map.
  llvm::SmallVector<uint64_t> EntriesToErase;
  // We keep track of all prior discarded entries so that we can avoid invoking
  // the symbolizer for such entries.
  llvm::DenseSet<uint64_t> AllVAddrsToDiscard;
  for (auto &Entry : StackMap) {
    for (const uint64_t VAddr : Entry.getSecond()) {
      // Check if we have already symbolized and cached the result or if we
      // don't want to attempt symbolization since we know this address is bad.
      // In this case the address is also removed from the current callstack.
      if (SymbolizedFrame.count(VAddr) > 0 ||
          AllVAddrsToDiscard.contains(VAddr))
        continue;

      // Unit tests may provide one mock symbolizer directly. Production reads
      // instead route each PC through its matched image; unlisted images have
      // no supplied debug information and their frames are filtered out.
      ProfiledModule *Module = nullptr;
      symbolize::SymbolizableModule *FrameSymbolizer = Symbolizer.get();
      object::SectionedAddress Address{VAddr};
      if (!FrameSymbolizer) {
        Module = findModule(VAddr);
        if (!Module) {
          AllVAddrsToDiscard.insert(VAddr);
          continue;
        }
        FrameSymbolizer = Module->Symbolizer.get();
        Address = getModuleOffset(VAddr, *Module);
      }
      Expected<DIInliningInfo> DIOr = FrameSymbolizer->symbolizeInlinedCode(
          Address, Specifier, /*UseSymbolTable=*/false);
      if (!DIOr)
        return DIOr.takeError();
      DIInliningInfo DI = DIOr.get();

      // Drop frames which we can't symbolize or if they belong to the runtime.
      if (DI.getNumberOfFrames() == 0 ||
          DI.getFrame(0).FunctionName == DILineInfo::BadString ||
          isRuntimePath(DI.getFrame(0).FileName)) {
        AllVAddrsToDiscard.insert(VAddr);
        continue;
      }

      for (size_t I = 0, NumFrames = DI.getNumberOfFrames(); I < NumFrames;
           I++) {
        const auto &DIFrame = DI.getFrame(I);
        // Qualify names with a stable module identity only for multi-binary
        // profiles. Retain legacy GUIDs for single-binary profiles and mocks.
        const uint64_t Guid =
            Module && ProfiledModules.size() > 1
                ? IndexedMemProfRecord::getGUID(DIFrame.FunctionName,
                                                Module->ModuleId)
                : IndexedMemProfRecord::getGUID(DIFrame.FunctionName);
        // Compiler-generated locations can precede a reported function start.
        // Clamp those to zero rather than recording a wrapped unsigned offset.
        const uint32_t LineOffset = DIFrame.Line >= DIFrame.StartLine
                                        ? DIFrame.Line - DIFrame.StartLine
                                        : 0;
        Frame F(Guid, LineOffset, DIFrame.Column,
                      // Only the last entry is not an inlined location.
                      I != NumFrames - 1);
        // Merge consumes IdToFrame directly, rather than the record iterator
        // below. Keep names on those frames as well so the indexed writer can
        // preserve them. The GUID-to-name map still serves iterator clients.
        if (KeepSymbolName) {
          F.SymbolName = DIFrame.FunctionName;
          GuidToSymbolName.insert({Guid, DIFrame.FunctionName});
        }

        const FrameId Hash = F.hash();
        IdToFrame.insert({Hash, F});
        SymbolizedFrame[VAddr].push_back(Hash);
      }
    }

    auto &CallStack = Entry.getSecond();
    llvm::erase_if(CallStack, [&AllVAddrsToDiscard](const uint64_t A) {
      return AllVAddrsToDiscard.contains(A);
    });
    if (CallStack.empty())
      EntriesToErase.push_back(Entry.getFirst());
  }

  // Drop the entries where the callstack is empty.
  for (const uint64_t Id : EntriesToErase) {
    StackMap.erase(Id);
    CallstackProfileData.erase(Id);
  }

  if (StackMap.empty())
    return make_error<InstrProfError>(
        instrprof_error::malformed,
        "no entries in callstack map after symbolization");

  return Error::success();
}
#else // ParmidaMacroDSO
Error RawMemProfReader::symbolizeAndFilterStackFrames() {
  // The specifier to use when symbolization is requested.
  const DILineInfoSpecifier Specifier(
      DILineInfoSpecifier::FileLineInfoKind::RawValue,
      DILineInfoSpecifier::FunctionNameKind::LinkageName);

  // For entries where all PCs in the callstack are discarded, we erase the
  // entry from the stack map.
  llvm::SmallVector<uint64_t> EntriesToErase;
  // We keep track of all prior discarded entries so that we can avoid invoking
  // the symbolizer for such entries.
  llvm::DenseSet<uint64_t> AllVAddrsToDiscard;
  for (auto &Entry : StackMap) {
    for (const uint64_t VAddr : Entry.getSecond()) {
      // Check if we have already symbolized and cached the result or if we
      // don't want to attempt symbolization since we know this address is bad.
      // In this case the address is also removed from the current callstack.
      if (SymbolizedFrame.count(VAddr) > 0 ||
          AllVAddrsToDiscard.contains(VAddr))
        continue;

      Expected<DIInliningInfo> DIOr = Symbolizer->symbolizeInlinedCode(
          getModuleOffset(VAddr), Specifier, /*UseSymbolTable=*/false);
      if (!DIOr)
        return DIOr.takeError();
      DIInliningInfo DI = DIOr.get();

      // Drop frames which we can't symbolize or if they belong to the runtime.
      if (DI.getFrame(0).FunctionName == DILineInfo::BadString ||
          isRuntimePath(DI.getFrame(0).FileName)) {
        AllVAddrsToDiscard.insert(VAddr);
        continue;
      }

      for (size_t I = 0, NumFrames = DI.getNumberOfFrames(); I < NumFrames;
           I++) {
        const auto &DIFrame = DI.getFrame(I);
        const uint64_t Guid =
            IndexedMemProfRecord::getGUID(DIFrame.FunctionName);
        const Frame F(Guid, DIFrame.Line - DIFrame.StartLine, DIFrame.Column,
                      // Only the last entry is not an inlined location.
                      I != NumFrames - 1);
        // Here we retain a mapping from the GUID to symbol name instead of
        // adding it to the frame object directly to reduce memory overhead.
        // This is because there can be many unique frames, particularly for
        // callsite frames.
        if (KeepSymbolName)
          GuidToSymbolName.insert({Guid, DIFrame.FunctionName});

        const FrameId Hash = F.hash();
        IdToFrame.insert({Hash, F});
        SymbolizedFrame[VAddr].push_back(Hash);
      }
    }

    auto &CallStack = Entry.getSecond();
    llvm::erase_if(CallStack, [&AllVAddrsToDiscard](const uint64_t A) {
      return AllVAddrsToDiscard.contains(A);
    });
    if (CallStack.empty())
      EntriesToErase.push_back(Entry.getFirst());
  }

  // Drop the entries where the callstack is empty.
  for (const uint64_t Id : EntriesToErase) {
    StackMap.erase(Id);
    CallstackProfileData.erase(Id);
  }

  if (StackMap.empty())
    return make_error<InstrProfError>(
        instrprof_error::malformed,
        "no entries in callstack map after symbolization");

  return Error::success();
}
#endif // ParmidaMacroDSO

Error RawMemProfReader::readRawProfile(
    std::unique_ptr<MemoryBuffer> DataBuffer) {
  const char *Next = DataBuffer->getBufferStart();

  while (Next < DataBuffer->getBufferEnd()) {
    auto *Header = reinterpret_cast<const memprof::Header *>(Next);

    // Read in the segment information, check whether its the same across all
    // profiles in this binary file.
#if ParmidaMacroDSO
    auto ParsedEntries = readSegmentEntries(Next + Header->SegmentOffset,
                                           Next + Header->MIBOffset);
    if (!ParsedEntries)
      return ParsedEntries.takeError();
    const auto &Entries = *ParsedEntries;
#else // ParmidaMacroDSO
    const llvm::SmallVector<SegmentEntry> Entries =
        readSegmentEntries(Next + Header->SegmentOffset);
#endif // ParmidaMacroDSO
    if (!SegmentInfo.empty() && SegmentInfo != Entries) {
      // We do not expect segment information to change when deserializing from
      // the same binary profile file. This can happen if dynamic libraries are
      // loaded/unloaded between profile dumping.
      return make_error<InstrProfError>(
          instrprof_error::malformed,
          "memprof raw profile has different segment information");
    }
    SegmentInfo.assign(Entries.begin(), Entries.end());

    // Read in the MemInfoBlocks. Merge them based on stack id - we assume that
    // raw profiles in the same binary file are from the same process so the
    // stackdepot ids are the same.
    for (const auto &Value : readMemInfoBlocks(Next + Header->MIBOffset)) {
      if (CallstackProfileData.count(Value.first)) {
        CallstackProfileData[Value.first].Merge(Value.second);
      } else {
        CallstackProfileData[Value.first] = Value.second;
      }
    }

    // Read in the callstack for each ids. For multiple raw profiles in the same
    // file, we expect that the callstack is the same for a unique id.
    const CallStackMap CSM = readStackInfo(Next + Header->StackOffset);
    if (StackMap.empty()) {
      StackMap = CSM;
    } else {
      if (mergeStackMap(CSM, StackMap))
        return make_error<InstrProfError>(
            instrprof_error::malformed,
            "memprof raw profile got different call stack for same id");
    }

    Next += Header->TotalSize;
  }

  return Error::success();
}

#if ParmidaMacroDSO
RawMemProfReader::ProfiledModule *
// setupForSymbolization sorts by range end. Skip ranges ending at or before
// this PC, then check the start as well so gaps are not assigned to a DSO.
// Runtime ranges are half-open: [start, end), matching this older raw writer.
RawMemProfReader::findModule(uint64_t VirtualAddress) const {
  auto It = std::upper_bound(
      ProfiledModules.begin(), ProfiledModules.end(), VirtualAddress,
      [](uint64_t Address, const std::unique_ptr<ProfiledModule> &Module) {
        return Address < Module->ProfiledTextSegmentEnd;
      });
  if (It == ProfiledModules.end() ||
      VirtualAddress < (*It)->ProfiledTextSegmentStart)
    return nullptr;
  return It->get();
}

object::SectionedAddress
// Undo the image's runtime relocation using its own ELF text address. This
// supports randomized DSO/PIE placement without assuming a zero file offset;
// the selected symbolizer then receives an address in its binary's coordinates.
RawMemProfReader::getModuleOffset(uint64_t VirtualAddress,
                                  const ProfiledModule &Module) const {
  assert(VirtualAddress >= Module.ProfiledTextSegmentStart &&
         VirtualAddress < Module.ProfiledTextSegmentEnd);
  return object::SectionedAddress{VirtualAddress -
                                  Module.ProfiledTextSegmentStart +
                                  Module.PreferredTextSegmentAddress};
}
#else // ParmidaMacroDSO
object::SectionedAddress
RawMemProfReader::getModuleOffset(const uint64_t VirtualAddress) {
  LLVM_DEBUG({
  SegmentEntry *ContainingSegment = nullptr;
  for (auto &SE : SegmentInfo) {
    if (VirtualAddress > SE.Start && VirtualAddress <= SE.End) {
      ContainingSegment = &SE;
    }
  }

  // Ensure that the virtual address is valid.
  assert(ContainingSegment && "Could not find a segment entry");
  });

  // TODO: Compute the file offset based on the maps and program headers. For
  // now this only works for non PIE binaries.
  return object::SectionedAddress{VirtualAddress};
}
#endif // ParmidaMacroDSO

Error RawMemProfReader::readNextRecord(GuidMemProfRecordPair &GuidRecord) {
  if (FunctionProfileData.empty())
    return make_error<InstrProfError>(instrprof_error::empty_raw_profile);

  if (Iter == FunctionProfileData.end())
    return make_error<InstrProfError>(instrprof_error::eof);

  auto IdToFrameCallback = [this](const FrameId Id) {
    Frame F = this->idToFrame(Id);
    if (!this->KeepSymbolName)
      return F;
    auto Iter = this->GuidToSymbolName.find(F.Function);
    assert(Iter != this->GuidToSymbolName.end());
    F.SymbolName = Iter->getSecond();
    return F;
  };

  const IndexedMemProfRecord &IndexedRecord = Iter->second;
  GuidRecord = {Iter->first, MemProfRecord(IndexedRecord, IdToFrameCallback)};
  Iter++;
  return Error::success();
}
} // namespace memprof
} // namespace llvm
