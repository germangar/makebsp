#include "rr2.h"

#include <radeon_rays.h>
#include <radeon_rays_cl.h>
#include "except.h"

#include <exception>
#include <cstring>
#include <mutex>
#include <cstdint>
#include <cstddef>

/*
 * Phase 12 (studies/phase12_rr2_dispatcher_plan.md): RR2/OpenCL bridge.
 *
 * Exception contract: RadeonRays::Exception is NOT derived from
 * std::exception, so every entry point catches it explicitly along with
 * Calc::Exception, std::exception, and unknown exceptions.
 */

/* Layout locks (audit findings #2/#31; sizes pinned in the plan §4.4). */
static_assert(sizeof(rr2_ray_t) == sizeof(RadeonRays::ray),
              "rr2_ray_t must mirror RadeonRays::ray exactly (48 bytes)");
static_assert(sizeof(rr2_hit_t) == sizeof(RadeonRays::Intersection),
              "rr2_hit_t must mirror RadeonRays::Intersection exactly (32 bytes)");
static_assert(offsetof(rr2_ray_t, o) == offsetof(RadeonRays::ray, o),
              "rr2_ray_t::o offset mismatch");
static_assert(offsetof(rr2_ray_t, d) == offsetof(RadeonRays::ray, d),
              "rr2_ray_t::d offset mismatch");
static_assert(offsetof(rr2_ray_t, extra) == offsetof(RadeonRays::ray, extra),
              "rr2_ray_t::extra offset mismatch");
static_assert(offsetof(rr2_hit_t, shapeid) == offsetof(RadeonRays::Intersection, shapeid),
              "rr2_hit_t::shapeid offset mismatch");
static_assert(offsetof(rr2_hit_t, primid) == offsetof(RadeonRays::Intersection, primid),
              "rr2_hit_t::primid offset mismatch");
static_assert(offsetof(rr2_hit_t, uvwt) == offsetof(RadeonRays::Intersection, uvwt),
              "rr2_hit_t::uvwt offset mismatch");

extern "C" {
qboolean rr2ContextReady = qfalse;
qboolean rr2SceneReady = qfalse;
}

namespace
{
    /* 4.1: unified scene uses one explicit shape id. */
    const int RR2_UNIFIED_SHAPE_ID = 0;

    RadeonRays::IntersectionApi *g_rr2Api = nullptr;
    RadeonRays::Shape *g_rr2Shape = nullptr;

    /* 4.10: global mutex around RR2 query/map/unmap critical sections. */
    std::mutex g_rr2Mutex;

    const char *Rr2DeviceTypeName(RadeonRays::DeviceInfo::Type type)
    {
        switch (type)
        {
            case RadeonRays::DeviceInfo::kGpu: return "GPU";
            case RadeonRays::DeviceInfo::kCpu: return "CPU";
            case RadeonRays::DeviceInfo::kAccelerator: return "accelerator";
        }
        return "unknown";
    }

    void Rr2ReportException(const char *what)
    {
        _printf("RadeonRays: %s\n", what ? what : "unknown exception");
    }

    void Rr2ReportUnknown()
    {
        _printf("RadeonRays: unknown exception\n");
    }

    /* Named RAII guards (cross-audit finding #13). Implementation-local to
     * rr2.cpp; no C header exposure. */
    class Rr2BufferGuard
    {
    public:
        Rr2BufferGuard(RadeonRays::IntersectionApi *api, RadeonRays::Buffer *buf)
            : m_api(api), m_buf(buf) {}
        ~Rr2BufferGuard()
        {
            if (m_api && m_buf)
            {
                try { m_api->DeleteBuffer(m_buf); }
                catch (...) {}
            }
        }
    private:
        Rr2BufferGuard(const Rr2BufferGuard &);
        Rr2BufferGuard &operator=(const Rr2BufferGuard &);
        RadeonRays::IntersectionApi *m_api;
        RadeonRays::Buffer *m_buf;
    };

    class Rr2EventGuard
    {
    public:
        Rr2EventGuard(RadeonRays::IntersectionApi *api, RadeonRays::Event *ev)
            : m_api(api), m_ev(ev) {}
        ~Rr2EventGuard()
        {
            if (m_api && m_ev)
            {
                try { m_api->DeleteEvent(m_ev); }
                catch (...) {}
            }
        }
        RadeonRays::Event *get() const { return m_ev; }
    private:
        Rr2EventGuard(const Rr2EventGuard &);
        Rr2EventGuard &operator=(const Rr2EventGuard &);
        RadeonRays::IntersectionApi *m_api;
        RadeonRays::Event *m_ev;
    };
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
                    static_cast<unsigned>(idx), name, vendor, Rr2DeviceTypeName(info.type));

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
    catch (const RadeonRays::Exception &e)
    {
        Rr2ReportException(e.what());
    }
    catch (const Calc::Exception &e)
    {
        Rr2ReportException(e.what());
    }
    catch (const std::exception &e)
    {
        Rr2ReportException(e.what());
    }
    catch (...)
    {
        Rr2ReportUnknown();
    }

    return qfalse;
}

extern "C" qboolean RR2_CreateSharedContext(cl_context context, cl_device_id device,
                                            cl_command_queue queue)
{
    if (rr2ContextReady)
        return qtrue;

    if (!context || !device || !queue)
    {
        _printf("RadeonRays shared context: invalid OpenCL handles.\n");
        return qfalse;
    }

    try
    {
        g_rr2Api = RadeonRays::CreateFromOpenClContext(context, device, queue);
        if (g_rr2Api == nullptr)
        {
            _printf("RadeonRays shared context creation returned null.\n");
            return qfalse;
        }

        /* 4.12: pin the intersector/BVH options before any geometry Commit. */
        g_rr2Api->SetOption("acc.type", "bvh");
        g_rr2Api->SetOption("bvh.force2level", "0");
        g_rr2Api->SetOption("bvh.builder", "median");
        g_rr2Api->SetOption("bvh.sah.use_splits", "0");

        rr2ContextReady = qtrue;
        return qtrue;
    }
    catch (const RadeonRays::Exception &e)
    {
        Rr2ReportException(e.what());
    }
    catch (const Calc::Exception &e)
    {
        Rr2ReportException(e.what());
    }
    catch (const std::exception &e)
    {
        Rr2ReportException(e.what());
    }
    catch (...)
    {
        Rr2ReportUnknown();
    }

    g_rr2Api = nullptr;
    rr2ContextReady = qfalse;
    return qfalse;
}

extern "C" qboolean RR2_CommitUnifiedMesh(const float *verts, int vertCount,
                                          const int *faces, int faceCount)
{
    if (rr2SceneReady)
        return qtrue;

    if (!rr2ContextReady || !g_rr2Api)
    {
        _printf("RadeonRays unified mesh: shared context not ready.\n");
        return qfalse;
    }

    if (!verts || !faces || vertCount <= 0 || faceCount <= 0)
    {
        _printf("RadeonRays unified mesh: empty geometry; RR2 disabled.\n");
        return qfalse;
    }

    try
    {
        g_rr2Shape = g_rr2Api->CreateMesh(
            verts, vertCount, (int)(3 * sizeof(float)),
            faces, 0, nullptr, faceCount);
        if (g_rr2Shape == nullptr)
        {
            _printf("RadeonRays unified mesh: CreateMesh returned null.\n");
            return qfalse;
        }

        /* Shape ID must be set BEFORE Commit(): the intersector bakes it into
         * face data during preprocessing (audit finding 6). */
        g_rr2Shape->SetId(RR2_UNIFIED_SHAPE_ID);
        g_rr2Api->AttachShape(g_rr2Shape);
        g_rr2Api->Commit();

        rr2SceneReady = qtrue;
        return qtrue;
    }
    catch (const RadeonRays::Exception &e)
    {
        Rr2ReportException(e.what());
    }
    catch (const Calc::Exception &e)
    {
        Rr2ReportException(e.what());
    }
    catch (const std::exception &e)
    {
        Rr2ReportException(e.what());
    }
    catch (...)
    {
        Rr2ReportUnknown();
    }

    if (g_rr2Shape)
    {
        try { g_rr2Api->DeleteShape(g_rr2Shape); }
        catch (...) {}
        g_rr2Shape = nullptr;
    }
    rr2SceneReady = qfalse;
    return qfalse;
}

extern "C" qboolean RR2_QueryIntersectionBatch(const rr2_ray_t *rays, int rayCount,
                                               rr2_hit_t *hits)
{
    if (rayCount <= 0)
        return qtrue; /* nothing to do; caller treats as success */

    if (!rr2ContextReady || !g_rr2Api || !rays || !hits)
        return qfalse;

    std::lock_guard<std::mutex> lock(g_rr2Mutex);

    try
    {
        RadeonRays::Buffer *rayBuf = g_rr2Api->CreateBuffer(
            (size_t)rayCount * sizeof(RadeonRays::ray), (void *)rays);
        Rr2BufferGuard rayGuard(g_rr2Api, rayBuf);

        RadeonRays::Buffer *hitBuf = g_rr2Api->CreateBuffer(
            (size_t)rayCount * sizeof(RadeonRays::Intersection), nullptr);
        Rr2BufferGuard hitGuard(g_rr2Api, hitBuf);

        /* 4.9 event flow: query → wait → map → wait → copy → unmap. */
        RadeonRays::Event *queryEvent = nullptr;
        g_rr2Api->QueryIntersection(rayBuf, rayCount, hitBuf, nullptr, &queryEvent);
        Rr2EventGuard queryGuard(g_rr2Api, queryEvent);
        if (queryGuard.get())
            queryGuard.get()->Wait();

        void *mapped = nullptr;
        RadeonRays::Event *mapEvent = nullptr;
        g_rr2Api->MapBuffer(hitBuf, RadeonRays::kMapRead, 0,
                            (size_t)rayCount * sizeof(RadeonRays::Intersection),
                            &mapped, &mapEvent);
        Rr2EventGuard mapGuard(g_rr2Api, mapEvent);
        if (mapGuard.get())
            mapGuard.get()->Wait();

        if (mapped == nullptr)
        {
            _printf("RadeonRays query: MapBuffer returned null.\n");
            return qfalse;
        }

        memcpy(hits, mapped, (size_t)rayCount * sizeof(RadeonRays::Intersection));

        g_rr2Api->UnmapBuffer(hitBuf, mapped, nullptr);
        return qtrue;
    }
    catch (const RadeonRays::Exception &e)
    {
        Rr2ReportException(e.what());
    }
    catch (const Calc::Exception &e)
    {
        Rr2ReportException(e.what());
    }
    catch (const std::exception &e)
    {
        Rr2ReportException(e.what());
    }
    catch (...)
    {
        Rr2ReportUnknown();
    }

    return qfalse;
}

extern "C" void RR2_DestroyContext(void)
{
    std::lock_guard<std::mutex> lock(g_rr2Mutex);

    if (g_rr2Shape && g_rr2Api)
    {
        try { g_rr2Api->DetachShape(g_rr2Shape); }
        catch (...) {}
        try { g_rr2Api->DeleteShape(g_rr2Shape); }
        catch (...) {}
        g_rr2Shape = nullptr;
    }
    rr2SceneReady = qfalse;

    if (g_rr2Api)
    {
        RadeonRays::IntersectionApi::Delete(g_rr2Api);
        g_rr2Api = nullptr;
    }
    rr2ContextReady = qfalse;
}
