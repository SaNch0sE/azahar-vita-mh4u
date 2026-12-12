// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>
#include <fmt/format.h>
#include "common/file_derived.h"
#include "common/file_util.h"
#include "common/hash.h"
#include "common/host_shared_memory.h"
#include "common/literals.h"
#include "common/logging/log.h"
#include "common/settings.h"
#include "common/string_util.h"
#include "common/swap.h"
#include "core/core.h"
#include "core/file_sys/ncch_container.h"
#include "core/file_sys/title_metadata.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/process.h"
#include "core/hle/kernel/resource_limit.h"
#include "core/hle/service/am/am.h"
#include "core/hle/service/cfg/cfg.h"
#include "core/hle/service/fs/archive.h"
#include "core/hle/service/fs/fs_user.h"
#include "core/hw/unique_data.h"
#include "core/loader/ncch.h"
#include "core/loader/smdh.h"
#include "core/loader/title_patches.h"
#include "core/memory.h"
#include "core/system_titles.h"
#include "network/network.h"

namespace Loader {

using namespace Common::Literals;
static constexpr u64 UPDATE_TID_HIGH = 0x0004000e00000000;
static constexpr u64 DLP_CHILD_TID_HIGH = 0x0004000100000000;

FileType AppLoader_NCCH::IdentifyType(FileUtil::IOFileBase* in_file) {
    u32 magic{};

    auto file = FileSys::NCCHContainer::AutoOpenNCCHNCSD(in_file);

    if (file->ReadAtArray<u32>(&magic, 1, 0x100)) {
        if (FileUtil::MakeMagic('N', 'C', 'S', 'D') == magic)
            return FileType::CCI;

        if (FileUtil::MakeMagic('N', 'C', 'C', 'H') == magic)
            return FileType::CXI;
    }

    return FileType::Error;
}

std::pair<std::optional<u32>, ResultStatus> AppLoader_NCCH::LoadCoreVersion() {
    if (!is_loaded) {
        ResultStatus res = base_ncch.Load();
        if (res != ResultStatus::Success) {
            return std::make_pair(std::nullopt, res);
        }
    }

    // Provide the core version from the exheader.
    auto& ncch_caps = overlay_ncch->exheader_header.arm11_system_local_caps;
    return std::make_pair(ncch_caps.core_version, ResultStatus::Success);
}

std::pair<std::optional<Kernel::MemoryMode>, ResultStatus> AppLoader_NCCH::LoadKernelMemoryMode() {
    if (!is_loaded) {
        ResultStatus res = base_ncch.Load();
        if (res != ResultStatus::Success) {
            return std::make_pair(std::nullopt, res);
        }
    }
    if (memory_mode_override.has_value()) {
        return std::make_pair(memory_mode_override, ResultStatus::Success);
    }

    // Provide the memory mode from the exheader.
    auto& ncch_caps = overlay_ncch->exheader_header.arm11_system_local_caps;
    auto mode = static_cast<Kernel::MemoryMode>(ncch_caps.system_mode.Value());
    return std::make_pair(mode, ResultStatus::Success);
}

std::pair<std::optional<Kernel::New3dsHwCapabilities>, ResultStatus>
AppLoader_NCCH::LoadNew3dsHwCapabilities() {
    if (!is_loaded) {
        ResultStatus res = base_ncch.Load();
        if (res != ResultStatus::Success) {
            return std::make_pair(std::nullopt, res);
        }
    }

    // Provide the capabilities from the exheader.
    auto& ncch_caps = overlay_ncch->exheader_header.arm11_system_local_caps;
    auto caps = Kernel::New3dsHwCapabilities{
        ncch_caps.enable_l2_cache != 0,
        ncch_caps.enable_804MHz_cpu != 0,
        static_cast<Kernel::New3dsMemoryMode>(ncch_caps.n3ds_mode),
    };
    return std::make_pair(std::move(caps), ResultStatus::Success);
}

bool AppLoader_NCCH::IsN3DSExclusive() {
    if (!is_loaded) {
        ResultStatus res = base_ncch.Load();
        if (res != ResultStatus::Success) {
            return false;
        }
    }

    std::vector<u8> smdh_buffer;
    if (ReadIcon(smdh_buffer) == ResultStatus::Success && IsValidSMDH(smdh_buffer)) {
        SMDH* smdh = reinterpret_cast<SMDH*>(smdh_buffer.data());
        return smdh->flags.n3ds_exclusive != 0;
    }

    return false;
}

ResultStatus AppLoader_NCCH::LoadExec(std::shared_ptr<Kernel::Process>& process) {
    using Kernel::CodeSet;

    if (!is_loaded)
        return ResultStatus::ErrorNotLoaded;

    // The ExeFS's own .code goes straight into the process's memory at its start (the image's
    // writer below), decompressed there: no copy of it on the heap, where twice the image could
    // fail on a fragmented heap. An override file, a patch or a prototype still go that way.
    const bool in_place = overlay_ncch->CodeLoadsInPlace();
    std::vector<u8> code;
    u64_le program_id;
    if ((in_place || ResultStatus::Success == ReadCode(code)) &&
        ResultStatus::Success == ReadProgramId(program_id)) {
        if (!in_place && IsGbaVirtualConsole(code)) {
            LOG_ERROR(Loader, "Encountered unsupported GBA Virtual Console code section.");
            return ResultStatus::ErrorGbaTitle;
        }

        std::string process_name = Common::StringFromFixedZeroTerminatedBuffer(
            (const char*)overlay_ncch->exheader_header.codeset_info.name, 8);

        std::shared_ptr<CodeSet> codeset = system.Kernel().CreateCodeSet(process_name, program_id);
        loaded_program_id = program_id;

        codeset->CodeSegment().offset = 0;
        codeset->CodeSegment().addr = overlay_ncch->exheader_header.codeset_info.text.address;
        codeset->CodeSegment().size =
            overlay_ncch->exheader_header.codeset_info.text.num_max_pages * Memory::CITRA_PAGE_SIZE;

        codeset->RODataSegment().offset =
            codeset->CodeSegment().offset + codeset->CodeSegment().size;
        codeset->RODataSegment().addr = overlay_ncch->exheader_header.codeset_info.ro.address;
        codeset->RODataSegment().size =
            overlay_ncch->exheader_header.codeset_info.ro.num_max_pages * Memory::CITRA_PAGE_SIZE;

        // TODO(yuriks): Not sure if the bss size is added to the page-aligned .data size or just
        //               to the regular size. Playing it safe for now.
        u32 bss_page_size = (overlay_ncch->exheader_header.codeset_info.bss_size + 0xFFF) & ~0xFFF;
        if (!in_place) {
            // Grown exactly: by the .bss alone, the vector would take twice the image.
            code.reserve(code.size() + bss_page_size);
            code.resize(code.size() + bss_page_size, 0);
        }

        codeset->DataSegment().offset =
            codeset->RODataSegment().offset + codeset->RODataSegment().size;
        codeset->DataSegment().addr = overlay_ncch->exheader_header.codeset_info.data.address;
        codeset->DataSegment().size =
            overlay_ncch->exheader_header.codeset_info.data.num_max_pages *
                Memory::CITRA_PAGE_SIZE +
            bss_page_size;

        // Apply patches now that the entire codeset (including .bss) has been allocated
        if (!in_place) {
            // The read-only segments' pages as the title has them, by hash: the pages a patch
            // changes are put back after a save state's load (ReapplyCodePatch). Hashes, not a
            // copy: a copy of the segments (14 MiB for MH4U) beside .code failed on a heap a
            // title played before had fragmented.
            const std::size_t read_only_end =
                std::min<std::size_t>(codeset->DataSegment().offset, code.size());
            const std::vector<u64> page_hashes = CodePageHashes(code, read_only_end);
            const ResultStatus patch_result = overlay_ncch->ApplyCodePatch(code);
            if (patch_result != ResultStatus::Success &&
                patch_result != ResultStatus::ErrorNotUsed)
                return patch_result;
            if (patch_result == ResultStatus::Success) {
                NoteCodePatch(page_hashes, read_only_end, code, codeset->CodeSegment().addr);
            }
        }

        codeset->entrypoint = codeset->CodeSegment().addr;
        ResultStatus code_result = ResultStatus::Success;
        bool gba_virtual_console = false;
        if (in_place) {
            codeset->image_writer = [this, &code_result,
                                     &gba_virtual_console](const CodeSet::ImagePieces& image) {
                std::size_t size = 0;
                std::array<u8, 16> tail{};
                code_result = overlay_ncch->LoadCodeInto(image, size, tail);
                gba_virtual_console = code_result == ResultStatus::Success &&
                                      size >= tail.size() && IsGbaVirtualConsole(tail);
            };
        } else {
            codeset->memory = std::move(code);
        }

        process = system.Kernel().CreateProcess(std::move(codeset));

        // Attach a resource limit to the process based on the resource limit category
        const auto category = static_cast<Kernel::ResourceLimitCategory>(
            overlay_ncch->exheader_header.arm11_system_local_caps.resource_limit_category);
        process->resource_limit = system.Kernel().ResourceLimit().GetForCategory(category);

        // Update application max cpu setting. PM module uses the launch flags to determine
        // this, but using the resource limit category is close enough.
        if (category == Kernel::ResourceLimitCategory::Application) {
            process->resource_limit->ApplyAppMaxCPUSetting(
                process, overlay_ncch->exheader_header.arm11_system_local_caps.schedule_mode,
                overlay_ncch->exheader_header.arm11_system_local_caps.max_cpu);
        }

        // When running N3DS-unaware titles pm will lie about the amount of memory available.
        // This means RESLIMIT_COMMIT = APPMEMALLOC doesn't correspond to the actual size of
        // APPLICATION. See:
        // https://github.com/LumaTeam/Luma3DS/blob/e2778a45/sysmodules/pm/source/launch.c#L237
        auto& ncch_caps = overlay_ncch->exheader_header.arm11_system_local_caps;
        const auto o3ds_mode = *LoadKernelMemoryMode().first;
        const auto n3ds_mode = static_cast<Kernel::New3dsMemoryMode>(ncch_caps.n3ds_mode);
        const bool is_new_3ds = system.IsNew3ds();
        if (is_new_3ds && n3ds_mode == Kernel::New3dsMemoryMode::Legacy &&
            category == Kernel::ResourceLimitCategory::Application) {
            u64 new_limit = 0;
            switch (o3ds_mode) {
            case Kernel::MemoryMode::Prod:
                new_limit = 64_MiB;
                break;
            case Kernel::MemoryMode::Dev1:
                new_limit = 96_MiB;
                break;
            case Kernel::MemoryMode::Dev2:
                new_limit = 80_MiB;
                break;
            default:
                break;
            }
            process->resource_limit->SetLimitValue(Kernel::ResourceLimitType::Commit,
                                                   static_cast<s32>(new_limit));
        }

        // Set the default CPU core for this process
        process->ideal_processor =
            overlay_ncch->exheader_header.arm11_system_local_caps.ideal_processor;

        // Copy data while converting endianness
        using KernelCaps = std::array<u32, ExHeader_ARM11_KernelCaps::NUM_DESCRIPTORS>;
        KernelCaps kernel_caps;
        std::copy_n(overlay_ncch->exheader_header.arm11_kernel_caps.descriptors, kernel_caps.size(),
                    begin(kernel_caps));
        process->ParseKernelCaps(kernel_caps.data(), kernel_caps.size());

        s32 priority = overlay_ncch->exheader_header.arm11_system_local_caps.priority;
        u32 stack_size = overlay_ncch->exheader_header.codeset_info.stack_size;

        // On real HW this is done with FS:Reg, but we can be lazy
        auto fs_user = system.ServiceManager().GetService<Service::FS::FS_USER>("fs:USER");
        fs_user->RegisterProgramInfo(process->process_id, process->codeset->program_id, filepath);

        Service::FS::FS_USER::ProductInfo product_info{};
        std::memcpy(product_info.product_code.data(), overlay_ncch->ncch_header.product_code,
                    product_info.product_code.size());
        std::memcpy(&product_info.remaster_version,
                    overlay_ncch->exheader_header.codeset_info.flags.remaster_version,
                    sizeof(product_info.remaster_version));
        product_info.maker_code = overlay_ncch->ncch_header.maker_code;
        fs_user->RegisterProductInfo(process->process_id, product_info);

        process->Run(priority, stack_size);
        if (code_result != ResultStatus::Success) {
            return code_result;
        }
        title_patches_in = ApplyTitlePatches(system, *process);
        // The MT Framework render config, which the native core keeps at the player's engine
        // settings (Azahar's defaults where the player set none). A title searched once without
        // one is not searched again.
        SetEngineGuardTarget({});
        if (const EngineChoices known = EngineChoicesOf(program_id);
            known.scanned && !known.found) {
            LOG_INFO(Loader, "engine settings: {:016X} has no MT Framework render config",
                     static_cast<u64>(program_id));
        } else if (const RenderConfig config = FindRenderConfig(*process);
                   config.constructors == 0) {
            NoteEngineAbsent(program_id);
        } else {
            NoteEngineFound(program_id, config);
            SetEngineGuardTarget(EngineGuardTargetOf(config, EngineChoicesOf(program_id)));
        }
        const auto& code = product_info.product_code;
        const auto code_end = std::find(code.begin(), code.end(), u8{0});
        product_summary = fmt::format(
            "{}, version {}{}",
            std::string_view{reinterpret_cast<const char*>(code.data()),
                             static_cast<std::size_t>(code_end - code.begin())},
            static_cast<u16>(product_info.remaster_version),
            overlay_ncch == &update_ncch ? ", an update's" : "");
        title_patches_warning = Loader::TitlePatchesWarning(
            process->codeset->program_id,
            std::string_view{reinterpret_cast<const char*>(code.data()),
                             static_cast<std::size_t>(code_end - code.begin())},
            static_cast<u16>(product_info.remaster_version), title_patches_in);
        if (gba_virtual_console) {
            LOG_ERROR(Loader, "Encountered unsupported GBA Virtual Console code section.");
            return ResultStatus::ErrorGbaTitle;
        }
        return ResultStatus::Success;
    }
    return ResultStatus::Error;
}

void AppLoader_NCCH::ParseRegionLockoutInfo(u64 program_id) {
    if (Settings::values.region_value.GetValue() != Settings::REGION_VALUE_AUTO_SELECT) {
        return;
    }

    preferred_regions.clear();

    std::vector<u8> smdh_buffer;
    if (ReadIcon(smdh_buffer) == ResultStatus::Success && smdh_buffer.size() >= sizeof(SMDH)) {
        SMDH smdh;
        std::memcpy(&smdh, smdh_buffer.data(), sizeof(SMDH));
        u32 region_lockout = smdh.region_lockout;
        constexpr u32 REGION_COUNT = 7;
        for (u32 region = 0; region < REGION_COUNT; ++region) {
            if (region_lockout & 1) {
                preferred_regions.push_back(region);
            }
            region_lockout >>= 1;
        }
    } else {
        const auto region = Core::GetSystemTitleRegion(program_id);
        if (region.has_value()) {
            preferred_regions.push_back(region.value());
        }
    }
}

bool AppLoader_NCCH::IsGbaVirtualConsole(std::span<const u8> code) {
    if (code.size() < 0x10) [[unlikely]] {
        return false;
    }

    u32 gbaVcHeader[2];
    std::memcpy(gbaVcHeader, code.data() + code.size() - 0x10, sizeof(gbaVcHeader));
    return gbaVcHeader[0] == FileUtil::MakeMagic('.', 'C', 'A', 'A') && gbaVcHeader[1] == 1;
}

std::vector<u64> AppLoader_NCCH::CodePageHashes(std::span<const u8> code, std::size_t end) {
    std::vector<u64> hashes;
    hashes.reserve((end + CodePatchPage - 1) / CodePatchPage);
    for (std::size_t start = 0; start < end; start += CodePatchPage) {
        const std::size_t size = std::min(CodePatchPage, end - start);
        hashes.push_back(Common::ComputeHash64(code.data() + start, size));
    }
    return hashes;
}

void AppLoader_NCCH::NoteCodePatch(std::span<const u64> page_hashes, std::size_t end,
                                   std::span<const u8> patched, VAddr base) {
    code_patch_runs.clear();
    std::size_t bytes = 0;
    end = std::min(end, patched.size());
    for (std::size_t page = 0; page < page_hashes.size(); page++) {
        const std::size_t start = page * CodePatchPage;
        if (start >= end) {
            break;
        }
        const std::size_t size = std::min(CodePatchPage, end - start);
        if (Common::ComputeHash64(patched.data() + start, size) == page_hashes[page]) {
            continue;
        }
        // The whole page as patched: its other bytes are the title's read-only ones, so writing
        // them back is writing what they hold. Next to the run before, the run grows.
        if (!code_patch_runs.empty() &&
            code_patch_runs.back().offset + code_patch_runs.back().bytes.size() == start) {
            auto& run = code_patch_runs.back().bytes;
            run.insert(run.end(), patched.begin() + start, patched.begin() + start + size);
        } else {
            code_patch_runs.push_back({static_cast<u32>(start),
                                       std::vector<u8>(patched.begin() + start,
                                                       patched.begin() + start + size)});
        }
        bytes += size;
    }
    code_patch_base = base;
    LOG_INFO(Loader, "code patch: {} pages of the read-only segments in {} runs ({} bytes)",
             bytes / CodePatchPage, code_patch_runs.size(), bytes);
}

void AppLoader_NCCH::ReapplyCodePatch() {
    for (const auto& process : system.Kernel().GetProcessList()) {
        if (process->codeset == nullptr || process->codeset->program_id != loaded_program_id) {
            continue;
        }
        for (const CodePatchRun& run : code_patch_runs) {
            system.Memory().WriteBlock(*process, code_patch_base + run.offset, run.bytes.data(),
                                       run.bytes.size());
        }
        if (!code_patch_runs.empty()) {
            LOG_INFO(Loader, "code patch: {} runs put back after the state load",
                     code_patch_runs.size());
        }
        title_patches_in = ApplyTitlePatches(system, *process);
        TitlePatchesLoaded(system, *process, title_patches_in);
        return;
    }
    ASSERT_MSG(false, "code patch: no process of title {:016X} after the state load",
               loaded_program_id);
}

void AppLoader_NCCH::OpenUpdate(u64 program_id) {
    if ((program_id & 0xFFFFFFFF00000000) == DLP_CHILD_TID_HIGH) {
        return;
    }
    const u64 update_tid = (program_id & 0xFFFFFFFFULL) | UPDATE_TID_HIGH;
    update_ncch.OpenFile(
        Service::AM::GetTitleContentPath(Service::FS::MediaType::SDMC, update_tid));
    if (update_ncch.Load() == ResultStatus::Success) {
        overlay_ncch = &update_ncch;
    }
}

void AppLoader_NCCH::ScanEngine() {
    u64 program_id = 0;
    if (base_ncch.Load() != ResultStatus::Success ||
        ReadProgramId(program_id) != ResultStatus::Success) {
        return;
    }
    if (!is_loaded) {
        OpenUpdate(program_id);
    }
    if (!overlay_ncch->CodeLoadsInPlace()) {
        LOG_INFO(Loader,
                 "engine settings: {:016X}'s code is searched at its start: it is not the ExeFS's "
                 "own (an override, a patch or a prototype's)",
                 program_id);
        return;
    }
    const auto& info = overlay_ncch->exheader_header.codeset_info;
    const u32 text_size = info.text.num_max_pages * Memory::CITRA_PAGE_SIZE;
    const u32 ro_size = info.ro.num_max_pages * Memory::CITRA_PAGE_SIZE;
    const u32 image_size = text_size + ro_size + info.data.num_max_pages * Memory::CITRA_PAGE_SIZE;
    // Outside the heap, which may not have the whole image in one piece.
    const Common::HostSharedMemory image{image_size, "engine scan",
                                         Common::HostSharedMemory::Placement::OwnBlock};
    const std::span<u8> bytes{image.Data(), image_size};
    const std::array<std::span<u8>, 1> pieces{bytes};
    std::size_t size = 0;
    std::array<u8, 16> tail{};
    if (const ResultStatus result = overlay_ncch->LoadCodeInto(pieces, size, tail);
        result != ResultStatus::Success) {
        LOG_ERROR(Loader, "engine settings: {:016X}'s code not read ({})", program_id,
                  static_cast<int>(result));
        return;
    }
    const RenderConfig config = FindRenderConfig(
        program_id, info.text.address, bytes.first(text_size), info.ro.address,
        bytes.subspan(text_size, ro_size), info.data.address, bytes.subspan(text_size + ro_size));
    if (config.constructors == 0) {
        NoteEngineAbsent(program_id);
    } else {
        NoteEngineFound(program_id, config);
    }
}

ResultStatus AppLoader_NCCH::Load(std::shared_ptr<Kernel::Process>& process) {
    u64_le ncch_program_id;

    if (is_loaded)
        return ResultStatus::ErrorAlreadyLoaded;

    ResultStatus result = base_ncch.Load();
    if (result != ResultStatus::Success)
        return result;

    ReadProgramId(ncch_program_id);
    std::string program_id{fmt::format("{:016X}", ncch_program_id)};

    LOG_INFO(Loader, "Program ID: {}", program_id);

    OpenUpdate(ncch_program_id);

#ifdef ENABLE_ROOM
    if (auto room_member = Network::GetRoomMember().lock()) {
        Network::GameInfo game_info;
        ReadTitle(game_info.name);
        game_info.id = ncch_program_id;
        room_member->SendGameInfo(game_info);
    }
#endif

    is_loaded = true; // Set state to loaded

    result = LoadExec(process); // Load the executable into memory for booting
    if (ResultStatus::Success != result)
        return result;

    system.ArchiveManager().RegisterSelfNCCH(*this);

    ParseRegionLockoutInfo(ncch_program_id);

    return ResultStatus::Success;
}

ResultStatus AppLoader_NCCH::IsExecutable(bool& out_executable) {
    Loader::ResultStatus result = overlay_ncch->Load();
    if (result != Loader::ResultStatus::Success)
        return result;

    out_executable = overlay_ncch->ncch_header.is_executable != 0;
    return ResultStatus::Success;
}

ResultStatus AppLoader_NCCH::ReadCode(std::vector<u8>& buffer) {
    return overlay_ncch->LoadSectionExeFS(".code", buffer);
}

ResultStatus AppLoader_NCCH::ReadIcon(std::vector<u8>& buffer) {
    return overlay_ncch->LoadSectionExeFS("icon", buffer);
}

ResultStatus AppLoader_NCCH::ReadBanner(std::vector<u8>& buffer) {
    return overlay_ncch->LoadSectionExeFS("banner", buffer);
}

ResultStatus AppLoader_NCCH::ReadLogo(std::vector<u8>& buffer) {
    return overlay_ncch->LoadSectionExeFS("logo", buffer);
}

ResultStatus AppLoader_NCCH::ReadProgramId(u64& out_program_id) {
    ResultStatus result = base_ncch.ReadProgramId(out_program_id);
    if (result != ResultStatus::Success)
        return result;

    return ResultStatus::Success;
}

ResultStatus AppLoader_NCCH::ReadExtdataId(u64& out_extdata_id) {
    ResultStatus result = base_ncch.ReadExtdataId(out_extdata_id);
    if (result != ResultStatus::Success)
        return result;

    return ResultStatus::Success;
}

ResultStatus AppLoader_NCCH::ReadRomFS(std::shared_ptr<FileSys::RomFSReader>& romfs_file) {
    return base_ncch.ReadRomFS(romfs_file);
}

ResultStatus AppLoader_NCCH::ReadUpdateRomFS(std::shared_ptr<FileSys::RomFSReader>& romfs_file) {
    // Without an update, SelfNCCH's update RomFS is the base RomFS's own reader: a second reader
    // of the same file would have the small cache.
    return update_ncch.ReadRomFS(romfs_file);
}

ResultStatus AppLoader_NCCH::DumpRomFS(const std::string& target_path) {
    return base_ncch.DumpRomFS(target_path);
}

ResultStatus AppLoader_NCCH::DumpUpdateRomFS(const std::string& target_path) {
    u64 program_id;
    ReadProgramId(program_id);
    u64 update_tid = (program_id & 0xFFFFFFFFULL) | UPDATE_TID_HIGH;
    update_ncch.OpenFile(
        Service::AM::GetTitleContentPath(Service::FS::MediaType::SDMC, update_tid));
    return update_ncch.DumpRomFS(target_path);
}

ResultStatus AppLoader_NCCH::ReadTitle(std::string& title) {
    std::vector<u8> data;
    Loader::SMDH smdh;
    ReadIcon(data);

    if (!Loader::IsValidSMDH(data)) {
        return ResultStatus::ErrorInvalidFormat;
    }

    std::memcpy(&smdh, data.data(), sizeof(Loader::SMDH));

    const auto& short_title = smdh.GetShortTitle(SMDH::TitleLanguage::English);
    auto title_end = std::find(short_title.begin(), short_title.end(), u'\0');
    title = Common::UTF16ToUTF8(std::u16string{short_title.begin(), title_end});

    return ResultStatus::Success;
}

AppLoader::CompressFileInfo AppLoader_NCCH::GetCompressFileInfo() {
    CompressFileInfo info{};
    if (base_ncch.LoadHeader() != ResultStatus::Success) {
        info.is_supported = false;
        return info;
    }
    info.is_supported = true;
    info.is_compressed = base_ncch.IsFileCompressed();
    if (base_ncch.IsNCSD()) {
        info.underlying_magic = std::array<u8, 4>({'N', 'C', 'S', 'D'});
        info.recommended_compressed_extension = "zcci";
        info.recommended_uncompressed_extension = "cci";
    } else {
        info.underlying_magic = std::array<u8, 4>({'N', 'C', 'C', 'H'});
        info.recommended_compressed_extension = "zcxi";
        info.recommended_uncompressed_extension = "cxi";
    }
    std::vector<u8> title_info_vec(sizeof(Service::AM::TitleInfo));
    Service::AM::TitleInfo* title_info =
        reinterpret_cast<Service::AM::TitleInfo*>(title_info_vec.data());
    title_info->tid = base_ncch.ncch_header.program_id;
    title_info->version = base_ncch.ncch_header.version;
    title_info->size =
        base_ncch.ncch_header.content_size * base_ncch.ncch_header.GetContentUnitSize();
    title_info->unused = title_info->type = 0;
    info.default_metadata.emplace("titleinfo", title_info_vec);

    return info;
}

bool AppLoader_NCCH::IsFileCompressed() {
    if (base_ncch.LoadHeader() != ResultStatus::Success) {
        return false;
    }
    return base_ncch.IsFileCompressed();
}

} // namespace Loader
