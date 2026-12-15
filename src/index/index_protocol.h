// index_protocol.h — pulse.exe <-> Pulse.Index.exe named-pipe protocol.
#pragma once
#include "../ipc/protocol.h"
#include "folder_size_protocol.h"
#include "index_types.h"

namespace pulse::index {

inline constexpr uint32_t kIndexMagic = 0x58444950; // 'PIDX'
inline constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\PulseIndex";
inline constexpr wchar_t kServiceName[] = L"PulseIndex";
inline constexpr wchar_t kMutexName[] = L"Local\\Pulse.Index.Singleton";
inline constexpr size_t kIndexMaxRequestPayload = 256 * 1024;
inline constexpr size_t kIndexMaxPayload = 48 * 1024 * 1024;
inline constexpr uint32_t kVolumePauseCapability = 0x56504c31; // optional status extension: VPL1
inline constexpr uint32_t kChangeSleepCapability = 0x43534c31; // CSL1: lease survives a journal-backed idle stop
// kFolderSizeV2Capability (0x46535632, 'FSV2') is defined in folder_size_protocol.h.

enum IndexMsg : uint32_t {
    REQ_IDX_STATUS = 1,
    REQ_IDX_SEARCH = 2,
    REQ_IDX_VOLUMES = 3,
    REQ_IDX_CHANGE_LEASE = 4,
    REQ_IDX_CHANGE_SUMMARIES = 5,
    REQ_IDX_CHANGE_DETAILS = 6,
    REQ_IDX_CHANGE_OBSERVED = 21,
    RSP_IDX_CHANGE_OBSERVED = 121,
    REQ_IDX_VOLUME_PAUSE = 20,
    RSP_IDX_VOLUME_PAUSE = 120,
    REQ_IDX_TEST_SHUTDOWN = 0x7fff0001,
    RSP_IDX_STATUS = 101,
    RSP_IDX_SEARCH = 102,
    RSP_IDX_VOLUMES = 103,
    RSP_IDX_CHANGE_LEASE = 104,
    RSP_IDX_CHANGE_SUMMARIES = 105,
    RSP_IDX_CHANGE_DETAILS = 106,
};

inline ipc::MsgHeader MakeIndexHdr(uint32_t type, uint32_t id, uint32_t size) {
    ipc::MsgHeader h;
    h.magic = kIndexMagic;
    h.type = type;
    h.request_id = id;
    h.payload_size = size;
    return h;
}

} // namespace pulse::index
