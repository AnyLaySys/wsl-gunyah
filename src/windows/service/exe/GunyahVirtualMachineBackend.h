#pragma once

#include <afunix.h>
#include "IVirtualMachineBackend.h"
#include "hvsocket.hpp"

class GunyahVirtualMachineBackend final : public IVirtualMachineBackend
{
public:
    GunyahVirtualMachineBackend(VmInstanceId identity, std::filesystem::path directory, std::filesystem::path disk, bool guiApps) :
        m_directory(std::move(directory)), m_disk(std::move(disk))
    {
        {
            const auto user = wil::impersonate_token(identity.UserToken.get());
            wil::unique_hfile access{CreateFileW(m_disk.c_str(), GENERIC_READ | GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
            THROW_LAST_ERROR_IF(!access);
        }
        m_description.Identity = std::move(identity);
        m_description.Backend = BackendKind::Gunyah;
        DWORD memoryGiB = 4;
        if (FAILED(wil::reg::get_value_dword_nothrow(
                HKEY_LOCAL_MACHINE, L"SOFTWARE\\Emulation", L"MemoryGiB", &memoryGiB)) ||
            memoryGiB < 1 || memoryGiB > 4)
        {
            memoryGiB = 4;
        }
        m_description.Memory.SizeBytes = static_cast<UINT64>(memoryGiB) << 30;
        m_description.Processor.Count = 4;
        m_description.Boot.Method = VmBootMethod::LinuxDirect;
        auto systemDisk = m_directory.parent_path() / L"system.vhd";
        if (guiApps && std::filesystem::exists(systemDisk) &&
            std::filesystem::exists(m_directory / std::format(L"guest-wslg-{}g.dtb", memoryGiB)))
        {
            m_systemDisk = std::move(systemDisk);
        }
        m_endpoint = m_directory / wsl::shared::string::GuidToString<wchar_t>(m_description.Identity.VmId);
    }

    ~GunyahVirtualMachineBackend() noexcept override
    {
        if (m_process && WaitForSingleObject(m_process.get(), 0) == WAIT_TIMEOUT)
        {
            TerminateProcess(m_process.get(), 1);
            WaitForSingleObject(m_process.get(), 5000);
        }
        if (m_watcher.joinable())
        {
            m_watcher.join();
        }
        if (m_registered)
        {
            wsl::windows::common::hvsocket::UnregisterGunyah(m_description.Identity.VmId);
        }
        DeleteFileW((m_endpoint.wstring() + L".in").c_str());
        DeleteFileW((m_endpoint.wstring() + L".out").c_str());
    }

    VmPlatformCapabilities GetCapabilities() const override { return {BackendKind::Gunyah, {}}; }
    VmDescription GetDescription() const override { return m_description; }
    VmState GetState() const override
    {
        if (!m_process)
        {
            return VmState::Created;
        }
        return m_exit.is_signaled() ? VmState::Stopped : VmState::Running;
    }
    VmTerminationInformation GetTerminationReason() const override { return m_termination; }
    wil::shared_event GetTerminationEvent() const override { return m_exit; }
    wil::shared_event GetCrashEvent() const override { return m_crash; }
    std::optional<std::filesystem::path> GetCrashLogPath() const override { return std::nullopt; }

    void Start() override
    {
        auto exe = m_directory / L"qemu-system-aarch64.exe";
        const auto memoryGiB = m_description.Memory.SizeBytes >> 30;
        const auto dtb = !m_systemDisk.empty() ? std::format(L"guest-wslg-{}g.dtb", memoryGiB) :
            memoryGiB == 4 ? L"guest.dtb" : std::format(L"guest-{}g.dtb", memoryGiB);
        auto command = std::format(
            L"\"{}\" -accel gunyah -machine virt -m {}G -kernel kernel -initrd initrd.img -dtb {} "
            L"-drive \"file={},format=vhdx,if=none,id=dr0\" -device virtio-blk-device,drive=dr0 "
            L"-netdev tap,id=net0 -device virtio-net-device,netdev=net0 -nographic -vsock-unix \"{}\"",
            exe.wstring(), memoryGiB, dtb, m_disk.wstring(), m_endpoint.wstring());

        if (!m_systemDisk.empty())
        {
            command += std::format(L" -system-disk \"{}\"", m_systemDisk.wstring());
        }

        SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
        wil::unique_hfile log{CreateFileW((m_directory / L"vmm.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                         &attributes, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)};
        THROW_LAST_ERROR_IF(!log);
        wil::unique_hfile input{CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ, &attributes, OPEN_EXISTING,
                                           FILE_ATTRIBUTE_NORMAL, nullptr)};
        THROW_LAST_ERROR_IF(!input);

        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput = input.get();
        startup.StartupInfo.hStdOutput = startup.StartupInfo.hStdError = log.get();
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        std::vector<std::byte> storage(bytes);
        startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        THROW_IF_WIN32_BOOL_FALSE(InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes));
        auto attributesCleanup = wil::scope_exit([&] { DeleteProcThreadAttributeList(startup.lpAttributeList); });
        HANDLE inherited[] = {input.get(), log.get()};
        THROW_IF_WIN32_BOOL_FALSE(UpdateProcThreadAttribute(
            startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr, nullptr));

        PROCESS_INFORMATION process{};
        THROW_IF_WIN32_BOOL_FALSE(CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, m_directory.c_str(), &startup.StartupInfo, &process));
        m_process.reset(process.hProcess);
        wil::unique_handle thread{process.hThread};

        m_watcher = std::thread([this] {
            WaitForSingleObject(m_process.get(), INFINITE);
            DWORD status = 1;
            GetExitCodeProcess(m_process.get(), &status);
            m_termination.Reason = status ? VmTerminationReason::Unknown : VmTerminationReason::Shutdown;
            m_termination.Details = std::format(L"Gunyah VMM exit code {}", status);
            m_exit.SetEvent();
            NotifyTerminated(m_description.Identity);
        });
    }

    void Terminate() override
    {
        if (m_process && WaitForSingleObject(m_process.get(), 0) == WAIT_TIMEOUT)
        {
            THROW_IF_WIN32_BOOL_FALSE(TerminateProcess(m_process.get(), 1));
        }
    }

    VmGuestListener CreateGuestListener(GuestServicePort port) override
    {
        THROW_HR_IF(E_NOTIMPL, port.Value != LX_INIT_UTILITY_VM_INIT_PORT);
        auto address = Address(L".in");
        wil::unique_socket socket{WSASocketW(AF_UNIX, SOCK_STREAM, 0, nullptr, 0, WSA_FLAG_OVERLAPPED)};
        THROW_LAST_ERROR_IF(!socket);
        CheckSocket(bind(socket.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)));
        CheckSocket(listen(socket.get(), SOMAXCONN));
        wsl::windows::common::hvsocket::RegisterGunyah(m_description.Identity.VmId, m_endpoint.wstring() + L".out");
        m_registered = true;
        return VmGuestListener{std::move(socket)};
    }

    wil::unique_socket ConnectGuest(GuestServicePort port) override
    {
        return wsl::windows::common::hvsocket::Connect(m_description.Identity.VmId, port.Value, m_exit.get());
    }

    VmDiskAttachment AttachDisk(const VmDiskRequest& request) override
    {
        const auto* disk = std::get_if<VmVirtualDiskSource>(&request.Source);
        THROW_HR_IF(E_NOTIMPL, !disk || request.UserDisk || request.ReadOnly);
        THROW_HR_IF(E_ACCESSDENIED, !IsDiskPath(disk->Path, m_disk));
        return Disk();
    }
    std::vector<VmDiskAttachment> GetAttachedDisks() const override { return {Disk()}; }
    void DetachDisk(VmDiskId) override { Unsupported(); }
    VmPersistentMemoryDevice AddPersistentMemory(const VmPersistentMemoryRequest&) override { Unsupported(); }
    VmGpuAttachment AddGpu(const VmGpuRequest&) override { Unsupported(); }
    VmFileSystemDevice CreateFileSystemDevice(const VmFileSystemDeviceRequest&) override { Unsupported(); }
    std::optional<VmFileSystemDevice> GetFileSystemDevice(const VmFileSystemDevicePredicate&) const override { return {}; }
    VmFileSystemDevice GetFileSystemDeviceStatus(VmDeviceId) override { Unsupported(); }
    VmFileSystemShare AddFileSystemShare(VmDeviceId, const VmFileSystemShareRequest&) override { Unsupported(); }
    std::optional<VmFileSystemShare> GetFileSystemShare(const VmFileSystemSharePredicate&) const override { return {}; }
    void RemoveFileSystemShare(VmShareId) override { Unsupported(); }
    VmSharedMemoryDevice AddSharedMemory(const VmSharedMemoryRequest&) override { Unsupported(); }
    void ConfigureGuestDma(const VmGuestDmaRequest&) override { Unsupported(); }
    void RemoveDevice(VmDeviceId) override { Unsupported(); }
    VmNetworkAttachment AddNetworkAdapter(const VmNetworkAdapterRequest&) override { Unsupported(); }
    void UpdateNetworkAdapter(VmDeviceId, const VmNetworkConfiguration&) override { Unsupported(); }
    void RemoveNetworkAdapter(VmDeviceId) override { Unsupported(); }
    VmPortBinding BindPort(VmDeviceId, const VmPortBindingRequest&) override { Unsupported(); }
    void UnbindPort(VmPortBindingId) override { Unsupported(); }
    IpAddress CreateVirtualAddress(VmDeviceId, const IpAddress&) override { Unsupported(); }
    void CreateDnsRecord(VmDeviceId, const VmDnsRecord&) override { Unsupported(); }

    bool HasSystemDisk() const noexcept { return !m_systemDisk.empty(); }

    static bool IsDiskPath(const std::filesystem::path& disk, const std::filesystem::path& expected)
    {
        auto view = [](const std::filesystem::path& path) {
            std::wstring_view value{path.native()};
            if (value.starts_with(LR"(\\?\)"))
            {
                value.remove_prefix(4);
            }
            return value;
        };
        auto left = view(disk);
        auto right = view(expected);
        return CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
            right.data(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
    }

    static void CheckSocket(int result)
    {
        if (result == SOCKET_ERROR)
        {
            THROW_WIN32(static_cast<DWORD>(WSAGetLastError()));
        }
    }

private:
    [[noreturn]] static void Unsupported() { THROW_HR(E_NOTIMPL); }

    SOCKADDR_UN Address(PCWSTR suffix) const
    {
        SOCKADDR_UN address{};
        address.sun_family = AF_UNIX;
        auto path = m_endpoint.wstring() + suffix;
        THROW_LAST_ERROR_IF(!WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1,
            address.sun_path, sizeof(address.sun_path), nullptr, nullptr));
        return address;
    }

    VmDiskAttachment Disk() const
    {
        return {{m_description.Identity, 1}, {0, 0}, false, false, m_disk.wstring(), false};
    }

    std::filesystem::path m_directory, m_disk, m_endpoint, m_systemDisk;
    VmDescription m_description{};
    VmTerminationInformation m_termination{};
    wil::shared_event m_exit{wil::EventOptions::ManualReset}, m_crash{wil::EventOptions::ManualReset};
    wil::unique_handle m_process;
    std::thread m_watcher;
    bool m_registered = false;
};
