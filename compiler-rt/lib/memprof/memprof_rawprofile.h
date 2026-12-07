#ifndef MEMPROF_RAWPROFILE_H_
#define MEMPROF_RAWPROFILE_H_

#include "memprof_mibmap.h"
#if ParmidaMacroDSO
#include "sanitizer_common/sanitizer_common.h"
#else // ParmidaMacroDSO
#include "sanitizer_common/sanitizer_procmaps.h"
#endif // ParmidaMacroDSO

namespace __memprof {
// Serialize the in-memory representation of the memprof profile to the raw
// binary format. The format itself is documented memprof_rawprofile.cpp.
#if ParmidaMacroDSO
u64 SerializeToRawProfile(
    MIBMapTy &BlockCache,
    __sanitizer::ArrayRef<__sanitizer::LoadedModule> Modules, char *&Buffer);
#else // ParmidaMacroDSO
u64 SerializeToRawProfile(MIBMapTy &BlockCache, MemoryMappingLayoutBase &Layout,
                          char *&Buffer);
#endif // ParmidaMacroDSO
} // namespace __memprof

#endif // MEMPROF_RAWPROFILE_H_
