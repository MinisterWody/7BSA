#pragma once
// The data an existing archive stores for one of its files, for bsarch::PackSource::stored: lets an
// update keep the compressed data of files it does not change instead of compressing them again.

#include "ba2_core.hpp"
#include "bsa_core.hpp"
#include "bsarch_pack.hpp"

#include <cstddef>

namespace sevenbsa::bsarch {

// Each fills `out` with what the archive stores for entry `index`, as its reader would decode it:
// the codec of its compressed blocks, the blocks' bytes (BSA: without the embedded name and the
// original-size prefix) and, for DX10 textures, the DDS header unpacking writes. Returns false when
// the record does not describe plain stored data that could be kept; throws on read errors.
bool stored_data(const Ba2GnrlArchive& archive, RandomAccessReader& reader, std::size_t index,
                 StoredData& out);
bool stored_data(const Ba2Dx10Archive& archive, RandomAccessReader& reader, std::size_t index,
                 StoredData& out);
bool stored_data(const BsaArchive& archive, RandomAccessReader& reader, std::size_t index, StoredData& out);

} // namespace sevenbsa::bsarch
