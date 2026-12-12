#pragma once

// Minimal 7-Zip external archive-handler ABI surface used by 7BSA.
// Interface IDs, method order, property IDs and enums are pinned to 7-Zip 26.06.
// Source reference: ip7z/7zip tag 26.06: IDecl.h, IStream.h, IProgress.h,
// PropID.h, Archive/IArchive.h.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <propidl.h>
#include <cstddef>
#include <cstdint>

using Byte = unsigned char;
using UInt32 = std::uint32_t;
using Int32 = std::int32_t;
using UInt64 = std::uint64_t;
using Int64 = std::int64_t;

// 7-Zip interface GUID scheme:
// {23170F69-40C1-278A-0000-00GG00SS0000}, group GG, sub-id SS.
#define B7Z_IID(name, group, sub)                                                                            \
    inline constexpr GUID IID_##name = {                                                                     \
        0x23170F69, 0x40C1, 0x278A, {0x00, 0x00, 0x00, (group), 0x00, (sub), 0x00, 0x00}}

B7Z_IID(IProgress, 0x00, 0x05);
B7Z_IID(ISequentialInStream, 0x03, 0x01);
B7Z_IID(ISequentialOutStream, 0x03, 0x02);
B7Z_IID(IInStream, 0x03, 0x03);
B7Z_IID(IOutStream, 0x03, 0x04);
B7Z_IID(IStreamGetSize, 0x03, 0x06);
B7Z_IID(IArchiveOpenCallback, 0x06, 0x10);
B7Z_IID(IArchiveOpenVolumeCallback, 0x06, 0x30);
B7Z_IID(IArchiveExtractCallback, 0x06, 0x20);
B7Z_IID(IInArchive, 0x06, 0x60);
B7Z_IID(IArchiveUpdateCallback, 0x06, 0x80);
B7Z_IID(IOutArchive, 0x06, 0xA0);
B7Z_IID(ISetProperties, 0x06, 0x03);
#undef B7Z_IID

struct IProgress : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetTotal(UInt64 total) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCompleted(const UInt64* completeValue) noexcept = 0;
};

struct ISequentialInStream : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Read(void* data, UInt32 size, UInt32* processedSize) noexcept = 0;
};
struct ISequentialOutStream : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Write(const void* data, UInt32 size,
                                            UInt32* processedSize) noexcept = 0;
};
struct IInStream : public ISequentialInStream {
    virtual HRESULT STDMETHODCALLTYPE Seek(Int64 offset, UInt32 seekOrigin, UInt64* newPosition) noexcept = 0;
};
struct IOutStream : public ISequentialOutStream {
    virtual HRESULT STDMETHODCALLTYPE Seek(Int64 offset, UInt32 seekOrigin, UInt64* newPosition) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE SetSize(UInt64 newSize) noexcept = 0;
};
struct IStreamGetSize : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetSize(UInt64* size) noexcept = 0;
};

namespace NFileTimeType {
enum EEnum { kNotDefined = -1, kWindows = 0, kUnix, kDOS, k1ns };
}

namespace NArchive {
namespace NHandlerPropID {
enum {
    kName = 0,
    kClassID,
    kExtension,
    kAddExtension,
    kUpdate,
    kKeepName,
    kSignature,
    kMultiSignature,
    kSignatureOffset,
    kAltStreams,
    kNtSecure,
    kFlags,
    kTimeFlags
};
}
namespace NExtract {
namespace NAskMode {
enum { kExtract = 0, kTest, kSkip, kReadExternal };
}
namespace NOperationResult {
enum {
    kOK = 0,
    kUnsupportedMethod,
    kDataError,
    kCRCError,
    kUnavailable,
    kUnexpectedEnd,
    kDataAfterEnd,
    kIsNotArc,
    kHeadersError,
    kWrongPassword
};
}
} // namespace NExtract
namespace NUpdate {
namespace NOperationResult {
enum { kOK = 0 };
}
} // namespace NUpdate
} // namespace NArchive

struct IArchiveOpenCallback : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetTotal(const UInt64* files, const UInt64* bytes) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCompleted(const UInt64* files, const UInt64* bytes) noexcept = 0;
};

struct IArchiveOpenVolumeCallback : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetProperty(PROPID propID, PROPVARIANT* value) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE GetStream(const wchar_t* name, IInStream** inStream) noexcept = 0;
};

struct IArchiveExtractCallback : public IProgress {
    virtual HRESULT STDMETHODCALLTYPE GetStream(UInt32 index, ISequentialOutStream** outStream,
                                                Int32 askExtractMode) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE PrepareOperation(Int32 askExtractMode) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE SetOperationResult(Int32 opRes) noexcept = 0;
};

struct IInArchive : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Open(IInStream* stream, const UInt64* maxCheckStartPosition,
                                           IArchiveOpenCallback* openCallback) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE Close() noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE GetNumberOfItems(UInt32* numItems) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProperty(UInt32 index, PROPID propID,
                                                  PROPVARIANT* value) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE Extract(const UInt32* indices, UInt32 numItems, Int32 testMode,
                                              IArchiveExtractCallback* extractCallback) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE GetArchiveProperty(PROPID propID, PROPVARIANT* value) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE GetNumberOfProperties(UInt32* numProps) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyInfo(UInt32 index, BSTR* name, PROPID* propID,
                                                      VARTYPE* varType) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE GetNumberOfArchiveProperties(UInt32* numProps) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE GetArchivePropertyInfo(UInt32 index, BSTR* name, PROPID* propID,
                                                             VARTYPE* varType) noexcept = 0;
};

struct IArchiveUpdateCallback : public IProgress {
    virtual HRESULT STDMETHODCALLTYPE GetUpdateItemInfo(UInt32 index, Int32* newData, Int32* newProps,
                                                        UInt32* indexInArchive) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProperty(UInt32 index, PROPID propID,
                                                  PROPVARIANT* value) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE GetStream(UInt32 index, ISequentialInStream** inStream) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE SetOperationResult(Int32 operationResult) noexcept = 0;
};

struct IOutArchive : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE UpdateItems(ISequentialOutStream* outStream, UInt32 numItems,
                                                  IArchiveUpdateCallback* updateCallback) noexcept = 0;
    virtual HRESULT STDMETHODCALLTYPE GetFileTimeType(UInt32* type) noexcept = 0;
};

struct ISetProperties : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetProperties(const wchar_t* const* names, const PROPVARIANT* values,
                                                    UInt32 numProps) noexcept = 0;
};

// Property IDs from 7-Zip 26.06 PropID.h. Keep the complete sequence so numeric
// values remain ABI-compatible even though 7BSA uses only a subset.
enum : PROPID {
    kpidNoProperty = 0,
    kpidMainSubfile,
    kpidHandlerItemIndex,
    kpidPath,
    kpidName,
    kpidExtension,
    kpidIsDir,
    kpidSize,
    kpidPackSize,
    kpidAttrib,
    kpidCTime,
    kpidATime,
    kpidMTime,
    kpidSolid,
    kpidCommented,
    kpidEncrypted,
    kpidSplitBefore,
    kpidSplitAfter,
    kpidDictionarySize,
    kpidCRC,
    kpidType,
    kpidIsAnti,
    kpidMethod,
    kpidHostOS,
    kpidFileSystem,
    kpidUser,
    kpidGroup,
    kpidBlock,
    kpidComment,
    kpidPosition,
    kpidPrefix,
    kpidNumSubDirs,
    kpidNumSubFiles,
    kpidUnpackVer,
    kpidVolume,
    kpidIsVolume,
    kpidOffset,
    kpidLinks,
    kpidNumBlocks,
    kpidNumVolumes,
    kpidTimeType,
    kpidBit64,
    kpidBigEndian,
    kpidCpu,
    kpidPhySize,
    kpidHeadersSize,
    kpidChecksum,
    kpidCharacts,
    kpidVa,
    kpidId,
    kpidShortName,
    kpidCreatorApp,
    kpidSectorSize,
    kpidPosixAttrib,
    kpidSymLink,
    kpidError,
    kpidTotalSize,
    kpidFreeSpace,
    kpidClusterSize,
    kpidVolumeName,
    kpidLocalName,
    kpidProvider,
    kpidNtSecure,
    kpidIsAltStream,
    kpidIsAux,
    kpidIsDeleted,
    kpidIsTree,
    kpidSha1,
    kpidSha256,
    kpidErrorType,
    kpidNumErrors,
    kpidErrorFlags,
    kpidWarningFlags,
    kpidWarning,
    kpidNumStreams,
    kpidNumAltStreams,
    kpidAltStreamsSize,
    kpidVirtualSize,
    kpidUnpackSize,
    kpidTotalPhySize,
    kpidVolumeIndex,
    kpidSubType,
    kpidShortComment,
    kpidCodePage,
    kpidIsNotArcType,
    kpidPhySizeCantBeDetected,
    kpidZerosTailIsAllowed,
    kpidTailSize,
    kpidEmbeddedStubSize,
    kpidNtReparse,
    kpidHardLink,
    kpidINode,
    kpidStreamId,
    kpidReadOnly,
    kpidOutName,
    kpidCopyLink,
    kpidArcFileName,
    kpidIsHash,
    kpidChangeTime,
    kpidUserId,
    kpidGroupId,
    kpidDeviceMajor,
    kpidDeviceMinor,
    kpidDevMajor,
    kpidDevMinor,
    kpid_NUM_DEFINED,
    kpidUserDefined = 0x10000
};

#define Z7_COM7F_IMF(f) HRESULT STDMETHODCALLTYPE f noexcept
#define Z7_COM7F_IMP_NONFINAL(f) HRESULT STDMETHODCALLTYPE f noexcept override;
#define Z7_IFACEM_IInArchive(x)                                                                              \
    x(Open(IInStream* stream, const UInt64* maxCheckStartPosition, IArchiveOpenCallback* openCallback))      \
        x(Close()) x(GetNumberOfItems(UInt32* numItems))                                                     \
            x(GetProperty(UInt32 index, PROPID propID, PROPVARIANT* value))                                  \
                x(Extract(const UInt32* indices, UInt32 numItems, Int32 testMode,                            \
                          IArchiveExtractCallback* extractCallback))                                         \
                    x(GetArchiveProperty(PROPID propID, PROPVARIANT* value))                                 \
                        x(GetNumberOfProperties(UInt32* numProps))                                           \
                            x(GetPropertyInfo(UInt32 index, BSTR* name, PROPID* propID, VARTYPE* varType))   \
                                x(GetNumberOfArchiveProperties(UInt32* numProps)) x(GetArchivePropertyInfo(  \
                                    UInt32 index, BSTR* name, PROPID* propID, VARTYPE* varType))
#define Z7_IFACEM_IOutArchive(x)                                                                             \
    x(UpdateItems(ISequentialOutStream* outStream, UInt32 numItems, IArchiveUpdateCallback* updateCallback)) \
        x(GetFileTimeType(UInt32* type))
#define Z7_IFACE_COM7_IMP_NONFINAL(name) Z7_IFACEM_##name(Z7_COM7F_IMP_NONFINAL)
