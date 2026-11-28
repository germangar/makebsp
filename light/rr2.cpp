#include "rr2.h"

#include <radeon_rays.h>
#include "except.h"

#include <exception>

namespace
{
    const char *DeviceTypeName(RadeonRays::DeviceInfo::Type type)
    {
        switch (type)
        {
            case RadeonRays::DeviceInfo::kGpu: return "GPU";
            case RadeonRays::DeviceInfo::kCpu: return "CPU";
            case RadeonRays::DeviceInfo::kAccelerator: return "accelerator";
        }
        return "unknown";
    }
}

extern "C" qboolean RR2_Init(void)
{
    using namespace RadeonRays;

    _printf("--- RadeonRays 2.0 OpenCL initialization ---\n");

    try
    {
        IntersectionApi::SetPlatform(DeviceInfo::kOpenCL);

        const std::uint32_t deviceCount = IntersectionApi::GetDeviceCount();
        _printf("RadeonRays OpenCL device count: %u\n", static_cast<unsigned>(deviceCount));
        if (deviceCount == 0)
        {
            _printf("No RadeonRays OpenCL devices found.\n");
            return qfalse;
        }

        int firstDevice = -1;
        int selectedDevice = -1;

        for (std::uint32_t idx = 0; idx < deviceCount; ++idx)
        {
            DeviceInfo info{};
            IntersectionApi::GetDeviceInfo(idx, info);

            const char *name = info.name ? info.name : "<unknown>";
            const char *vendor = info.vendor ? info.vendor : "<unknown>";

            _printf("  device[%u]: %s (%s, %s)\n",
                    static_cast<unsigned>(idx), name, vendor, DeviceTypeName(info.type));

            if (firstDevice < 0)
                firstDevice = static_cast<int>(idx);
            if (selectedDevice < 0 && info.type == DeviceInfo::kGpu)
                selectedDevice = static_cast<int>(idx);
        }

        if (selectedDevice < 0)
            selectedDevice = firstDevice;

        _printf("Creating RadeonRays IntersectionApi on device[%d]...\n", selectedDevice);
        IntersectionApi *api = IntersectionApi::Create(static_cast<std::uint32_t>(selectedDevice));
        if (api == nullptr)
        {
            _printf("RadeonRays IntersectionApi creation returned null.\n");
            return qfalse;
        }

        IntersectionApi::Delete(api);
        _printf("RadeonRays 2.0 OpenCL initialization succeeded.\n");
        return qtrue;
    }
    catch (const Calc::Exception &e)
    {
        _printf("RadeonRays initialization failed: %s\n", e.what());
    }
    catch (const std::exception &e)
    {
        _printf("RadeonRays initialization failed: %s\n", e.what());
    }
    catch (...)
    {
        _printf("RadeonRays initialization failed: unknown exception.\n");
    }

    return qfalse;
}
