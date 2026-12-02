// The VR title's Vulkan renderer: the native renderer's GL calls shadowed and replayed on Vulkan (native_vkgl.h).
#define VKGL_NO_MACROS
#define GL_GLEXT_PROTOTYPES 1
#include "native_vkgl.h"

#if defined(PS2X_VK)

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#include <glslang/SPIRV/GlslangToSpv.h>

#include <dlfcn.h>
#include <sys/stat.h>
#include <time.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <regex>
#include <string>
#include <unordered_map>
#include <vector>

namespace vkgl
{
namespace
{
    double nowS()
    {
        timespec t{};
        clock_gettime(CLOCK_MONOTONIC, &t);
        return t.tv_sec + t.tv_nsec * 1e-9;
    }

    // ---- Vulkan entry points (libvulkan.so.1 opened at run time) ----
#define VKGL_FNS(X)                                                                                                                       \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceQueueFamilyProperties)     \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr) X(vkGetPhysicalDeviceFeatures2)                     \
    X(vkEnumerateDeviceExtensionProperties) X(vkGetPhysicalDeviceProperties2) X(vkGetPhysicalDeviceImageFormatProperties)
#define VKGL_DFNS(X)                                                                                                                      \
    X(vkGetDeviceQueue) X(vkCreateCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer)                \
    X(vkQueueSubmit) X(vkCreateFence) X(vkGetFenceStatus) X(vkWaitForFences) X(vkResetFences) X(vkResetCommandBuffer) X(vkCreateBuffer) X(vkDestroyBuffer)  \
    X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindBufferMemory) X(vkMapMemory) X(vkCreateImage)          \
    X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView)                   \
    X(vkCreateSampler) X(vkCreateBufferView) X(vkDestroyBufferView) X(vkCreateDescriptorSetLayout) X(vkCreateDescriptorPool)            \
    X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreatePipelineLayout) X(vkCreateShaderModule) X(vkCreateGraphicsPipelines) \
    X(vkCmdPipelineBarrier) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) X(vkCmdBeginRendering) X(vkCmdEndRendering)            \
    X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer)            \
    X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask)   \
    X(vkCmdSetStencilReference) X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) X(vkCmdSetDepthCompareOp)                        \
    X(vkCmdSetStencilTestEnable) X(vkCmdSetStencilOp) X(vkCmdSetCullMode) X(vkCmdSetFrontFace) X(vkCmdClearAttachments)                 \
    X(vkCreateQueryPool) X(vkCmdResetQueryPool) X(vkCmdWriteTimestamp) X(vkGetQueryPoolResults) X(vkDeviceWaitIdle)          \
    X(vkCreatePipelineCache) X(vkGetPipelineCacheData) X(vkGetImageSubresourceLayout) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage)
#define VKGL_DECL(f) PFN_##f f = nullptr;
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
    PFN_vkCreateInstance vkCreateInstance = nullptr;
    VKGL_FNS(VKGL_DECL)
    VKGL_DFNS(VKGL_DECL)

    // ---- GL shadow state ----
    struct Tex
    {
        GLenum target = 0; // GL_TEXTURE_2D, GL_TEXTURE_2D_ARRAY, GL_TEXTURE_BUFFER (0: not yet bound)
        GLenum internal = 0;
        uint32_t w = 0, h = 0, layers = 1, levels = 1, levelsHint = 0;
        bool view = false; // a glTextureView of `orig`'s layer `layer`
        GLuint orig = 0;
        uint32_t layer = 0;
        GLuint buffer = 0; // GL_TEXTURE_BUFFER
        GLint minF = GL_NEAREST_MIPMAP_LINEAR, magF = GL_LINEAR, wrapS = GL_REPEAT, wrapT = GL_REPEAT, maxLevel = 1000;
        GLint dsMode = GL_DEPTH_COMPONENT;
        // Vulkan
        VkImage image = VK_NULL_HANDLE;
        VkFormat fmt = VK_FORMAT_UNDEFINED;
        uint32_t vkLevels = 0;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkImageView sampleView = VK_NULL_HANDLE, attachView = VK_NULL_HANDLE, mvView = VK_NULL_HANDLE;
        VkBufferView bview = VK_NULL_HANDLE;
        uint64_t gen = 0;
        uint64_t seededPass = ~0ull;
        uint64_t useSerial = 0;    // the last command buffer that drew with it or into it
        Tex *fastOwner = nullptr; // the image's texture behind the last slot
        uint32_t fastSlot[4] = {};
        uint64_t fastEpoch[4] = {};
        bool flipY = false, foreign = false; // an OpenXR swapchain image (not ours to free)
        bool rt = false; // drawn into (a framebuffer attachment): what a check seeds from GL
        std::vector<std::pair<uint64_t, int>> slots; // the bindless slots made for this name (key, kind)
    };
    struct Buf
    {
        size_t size = 0;
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        uint8_t *map = nullptr;
        uint64_t lastUse = 0; // the submission that last read it
        size_t cap = 0;       // what its Vulkan buffer holds (a power of two, at least size)
        uint64_t gen = 0;
    };
    struct Fbo
    {
        GLuint color = 0, depth = 0;
        int colorViews = 0, depthViews = 0; // multiview: 2
    };
    struct Shader
    {
        GLenum type = 0;
        std::string src;
    };
    struct Uni
    {
        std::string name;
        int offset = 0, stride = 0, count = 1, comps = 4;
    };
    struct Samp
    {
        std::string name;
        int kind = 0; // 0 sampler2D, 1 sampler2DArray, 2 samplerBuffer, 3 usampler2D
    };
    struct Program
    {
        std::vector<GLuint> shaders;
        std::map<GLint, std::string> locName;
        std::unordered_map<std::string, std::vector<uint32_t>> vals; // 4 words an element
        int vk = 0; // 0 not tried, 1 built, -1 failed
        VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
        std::vector<Uni> unis;
        uint32_t blockSize = 0;
        std::vector<uint8_t> block;
        bool dirty = true;
        uint32_t ringOffset = 0;
        uint64_t ringSerial = ~0ull;
        std::vector<Samp> samplers;
        std::vector<std::pair<int, bool>> inputs; // location, integer
        uint32_t id = 0;
    };
    struct Attrib
    {
        bool on = false;
        GLuint buffer = 0;
        GLint size = 4;
        GLenum type = GL_FLOAT;
        bool norm = false;
        GLsizei stride = 0;
        size_t offset = 0;
        GLuint divisor = 0;
    };
    struct Vao
    {
        Attrib a[8];
        GLuint elements = 0;
    };
    struct State
    {
        bool blend = false, depthTest = false, stencilTest = false, cull = false, depthClamp = false, scissor = false;
        GLenum bsrc = GL_ONE, bdst = GL_ZERO, bsrcA = GL_ONE, bdstA = GL_ZERO, beq = GL_FUNC_ADD, beqA = GL_FUNC_ADD;
        bool cmask[4] = {true, true, true, true};
        GLenum depthFunc = GL_LESS;
        bool depthMask = true;
        GLenum sfunc[2] = {GL_ALWAYS, GL_ALWAYS};
        GLint sref[2] = {0, 0};
        GLuint smask[2] = {0xFFFFFFFFu, 0xFFFFFFFFu}, swrite[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
        GLenum sfail[2] = {GL_KEEP, GL_KEEP}, szfail[2] = {GL_KEEP, GL_KEEP}, spass[2] = {GL_KEEP, GL_KEEP};
        GLint vp[4] = {0, 0, 0, 0};
        float clearColor[4] = {0, 0, 0, 0};
        double clearDepth = 1.0;
        GLint clearStencil = 0;
    };

    struct Pipe
    {
        VkPipeline p = VK_NULL_HANDLE;
    };
    struct PassRec
    {
        uint32_t ord, w, h, draws, q;
        uint8_t mv, depth, fdm, stereo;
        uint32_t label; // its first draw's program and uMode (program x 100 + mode)
    };
    struct Slot // a command buffer in flight
    {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkCommandBuffer pre = VK_NULL_HANDLE; // uploads ahead of cmd (submitted first)
        bool preRecording = false;
        VkFence fence = VK_NULL_HANDLE;
        bool submitted = false;
        uint64_t serial = 0;
        VkQueryPool queries = VK_NULL_HANDLE;
        bool timed = false;
        VkQueryPool passQ = VK_NULL_HANDLE; // SOTC_VK_PASS_TIMES
        std::vector<PassRec> passRecs;
        uint32_t passQUsed = 0;
        // the uniform ring
        VkBuffer ring = VK_NULL_HANDLE;
        VkDeviceMemory ringMem = VK_NULL_HANDLE;
        uint8_t *ringMap = nullptr;
        uint32_t ringUsed = 0;
        // staging
        struct Chunk
        {
            VkBuffer buf = VK_NULL_HANDLE;
            VkDeviceMemory mem = VK_NULL_HANDLE;
            uint8_t *map = nullptr;
            size_t size = 0, used = 0;
        };
        std::vector<Chunk> staging;
        std::vector<std::function<void()>> deferred; // run once this slot's work is done
    };

    struct Vk
    {
        bool ready = false, failed = false;
        void *lib = nullptr;
        VkInstance instance = VK_NULL_HANDLE;
        VkPhysicalDevice phys = VK_NULL_HANDLE;
        VkDevice dev = VK_NULL_HANDLE;
        VkQueue queue = VK_NULL_HANDLE;
        uint32_t family = 0;
        VkPhysicalDeviceMemoryProperties memProps{};
        VkPhysicalDeviceProperties props{};
        VkCommandPool pool = VK_NULL_HANDLE;
        std::array<Slot, 16> slots;
        int cur = 0;
        bool recording = false;
        uint64_t serial = 0, completed = 0;
        VkDescriptorSetLayout setLayout0 = VK_NULL_HANDLE, setLayout1 = VK_NULL_HANDLE;
        VkDescriptorPool dpool = VK_NULL_HANDLE;
        VkDescriptorSet set0 = VK_NULL_HANDLE;
        VkDescriptorSet set1[16] = {};
        VkPipelineLayout layout = VK_NULL_HANDLE;
        VkPipelineCache pipeCache = VK_NULL_HANDLE;
        std::unordered_map<uint64_t, VkSampler> samplers;
        std::unordered_map<uint64_t, Pipe> pipes;
        // bindless slots per kind
        static constexpr uint32_t kCap[4] = {16384, 1024, 64, 256};
        std::vector<uint32_t> freeSlots[4];
        uint32_t nextSlot[4] = {0, 0, 0, 0};
        std::unordered_map<uint64_t, uint32_t> slotOf; // (texture, gen, sampler key, kind) -> slot
        VkBuffer zero = VK_NULL_HANDLE;
        VkDeviceMemory zeroMem = VK_NULL_HANDLE;
        uint32_t ringAlign = 256;
        static constexpr uint32_t kRingBytes = 4u << 20;
    };

    // ---- the shadow ----
    Mode g_mode = Mode::Off;
    bool g_modeRead = false;
    std::unordered_map<GLuint, Tex> g_tex;
    std::unordered_map<GLuint, Buf> g_buf;
    std::unordered_map<GLuint, Fbo> g_fbo;
    std::unordered_map<GLuint, Shader> g_shader;
    std::unordered_map<GLuint, Program> g_prog;
    std::unordered_map<GLuint, Vao> g_vao;
    GLuint g_curVao = 0;
    State g_st;
    GLuint g_unit = 0;
    GLuint g_bound[16][3] = {}; // per unit: 2D, 2D_ARRAY, BUFFER
    GLuint g_bufBind[8] = {};   // ARRAY, (ELEMENT in the VAO), TEXTURE_BUFFER, DRAW_INDIRECT, COPY_READ, COPY_WRITE, PIXEL_PACK, PIXEL_UNPACK
    GLuint g_curProgram = 0, g_curFbo = 0;
    uint32_t g_nextProgramId = 1;
    GLuint g_nextName = 0x40000000u; // names made while GL is off
    bool g_glOff = false;            // SOTC_VK=1 with the session on Vulkan: GL isn't called on the frame path at all
    bool fwd() { return !g_glOff; }
    GLint g_packRowLength = 0;
    Vk g;

    // ---- foveation (SOTC_VR_FOVEATION) ----
    int fovLevelEnv()
    {
        static const int v = std::getenv("SOTC_VR_FOVEATION") ? std::atoi(std::getenv("SOTC_VR_FOVEATION")) : 0;
        return v;
    }
    struct FovMap
    {
        uint32_t fbW = 0, fbH = 0, mw = 0, mh = 0;
        struct Img
        {
            VkImage image = VK_NULL_HANDLE;
            VkDeviceMemory mem = VK_NULL_HANDLE;
            VkImageView view = VK_NULL_HANDLE;
            uint8_t *data = nullptr;
            VkDeviceSize pitch = 0, layerPitch = 0;
        } img[2];
        int cur = 0;
        bool made = false, failed = false, built = false;
        std::vector<uint8_t> frag; // per eye, per texel, x and y fragment sizes (1, 2, 4) as last written
        Foveation was;             // what it was built for
        double shaded[2] = {100, 100}; // the share of the picture's pixels shaded, per eye
        std::vector<int8_t> dir;      // per eye, texel and axis: the last change (-1 coarser, 1 finer)
        std::vector<double> dirAt;    // and when
    };
    struct Fov
    {
        bool wanted = false, available = false;
        uint32_t layers = 0;
        Foveation want;
        FovMap map;
        // stats since the last line
        uint64_t passes = 0, full = 0, builds = 0, changed = 0, frames = 0;
        uint64_t finer = 0, coarser = 0, flips = 0; // texel changes, and changes that undid one within 0.2 s (flicker)
        double buildMs = 0, buildMax = 0, shadedSum = 0;
        uint64_t shadedN = 0;
        int logged = 0;
        double logAt = 0;
    } g_fov;
    // the renderings of the stereo frame in order: their draw counts the frame before (which get the map)
    uint32_t g_rendOrd = 0;
    uint32_t g_fovCand = 0; // this stereo frame's passes the map could go on so far (SOTC_VK_FOV_PASSES)
    uint32_t g_lastDraws[256] = {};
    // SOTC_VK_PASS_TIMES: every rendering's GPU time by its place in the stereo frame
    bool passTimes()
    {
        static const bool on = std::getenv("SOTC_VK_PASS_TIMES") && std::atoi(std::getenv("SOTC_VK_PASS_TIMES")) != 0;
        return on;
    }
    struct PassAgg
    {
        double ms = 0;
        uint64_t n = 0, draws = 0, fdm = 0;
        uint32_t w = 0, h = 0;
        uint8_t mv = 0, depth = 0;
        uint32_t label = 0;
    };
    std::map<uint32_t, PassAgg> g_passAgg; // by ordinal (stereo frames); 1000 + n: the HUD and cinema renders together
    uint64_t g_passFrames = 0;

    // GL's own entry points behind the wrapped proc'd ones
    void (*g_glTexStorage3D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLsizei) = nullptr;
    void (*g_glTextureView)(GLuint, GLenum, GLuint, GLenum, GLuint, GLuint, GLuint, GLuint) = nullptr;
    void (*g_glFbMultiview)(GLenum, GLenum, GLuint, GLint, GLint, GLsizei) = nullptr;
    void (*g_glBufferStorage)(GLenum, GLsizeiptr, const void *, GLbitfield) = nullptr;
    void (*g_glDrawArraysBI)(GLenum, GLint, GLsizei, GLsizei, GLuint) = nullptr;
    void (*g_glDrawElementsBI)(GLenum, GLsizei, GLenum, const void *, GLsizei, GLuint) = nullptr;

    // ---- the capture ----
    bool g_inPass = false, g_inFrame = false, g_checkFrame = false;
    const char *g_passWhat = "", *g_frameWhat = "stereo";
    uint64_t g_passIndex = 0, g_frameIndex = 0, g_stereoFrames = 0;
    uint32_t g_passDraws = 0, g_framePasses = 0, g_frameDraws = 0, g_passInFrame = 0;
    // the recording's current Vulkan state
    struct Rec
    {
        bool rendering = false;
        GLuint fbo = 0;
        VkPipeline pipe = VK_NULL_HANDLE;
        uint32_t uboOffset = ~0u;
        bool setsBound = false;
        VkBuffer vb[8] = {};
        VkDeviceSize vbOff[8] = {};
        VkBuffer ib = VK_NULL_HANDLE;
        uint32_t pc[8] = {};
        bool pcValid = false;
        int dyn = 0; // 0: nothing set yet in this command buffer
        VkViewport vp{};
        bool dt = false, dw = false, st = false;
        VkCompareOp dcmp = VK_COMPARE_OP_NEVER;
        VkCullModeFlags cull = 0;
        uint32_t scm[2] = {}, swm[2] = {}, sref[2] = {};
        VkStencilOp sops[2][3] = {};
        VkCompareOp scmp[2] = {};
        uint32_t extentW = 0, extentH = 0;
        bool flipY = false;
        bool fdm = false;       // this rendering has the density map (its pipelines are made for it)
        uint32_t ord = ~0u;     // its place in the stereo frame
        uint32_t draws = 0;
        int passRec = -1;       // SOTC_VK_PASS_TIMES: its record in the slot
    } g_rec;
    // stats
    struct Stats
    {
        double cpu = 0, cpuMax = 0, frameCpu = 0, gpu = 0, pipeMs = 0, progMs = 0;
        uint64_t frames = 0, draws = 0, passes = 0, gpuFrames = 0, pipesMade = 0, progsMade = 0, progsCached = 0, progsFailed = 0, skipped = 0, uploads = 0, uploadBytes = 0;
        uint64_t checks = 0;
        std::map<std::string, uint64_t> skipWhy;
    } g_stats;
    int g_dumps = 0;

    void skip(const char *why)
    {
        ++g_stats.skipped;
        if (g_stats.skipWhy[why]++ == 0)
            std::fprintf(stderr, "[vk] a draw not replayed: %s\n", why);
    }

    // ---- Vulkan basics ----
    uint32_t memType(uint32_t bits, VkMemoryPropertyFlags want)
    {
        for (uint32_t i = 0; i < g.memProps.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (g.memProps.memoryTypes[i].propertyFlags & want) == want)
                return i;
        for (uint32_t i = 0; i < g.memProps.memoryTypeCount; ++i)
            if (bits & (1u << i))
                return i;
        return 0;
    }
    bool makeBuffer(size_t size, VkBufferUsageFlags usage, VkBuffer &buf, VkDeviceMemory &mem, uint8_t **map)
    {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = std::max<size_t>(size, 16);
        bi.usage = usage;
        if (vkCreateBuffer(g.dev, &bi, nullptr, &buf) != VK_SUCCESS)
            return false;
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(g.dev, buf, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = memType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (vkAllocateMemory(g.dev, &ai, nullptr, &mem) != VK_SUCCESS)
        {
            vkDestroyBuffer(g.dev, buf, nullptr);
            buf = VK_NULL_HANDLE;
            return false;
        }
        vkBindBufferMemory(g.dev, buf, mem, 0);
        if (map)
        {
            void *p = nullptr;
            vkMapMemory(g.dev, mem, 0, VK_WHOLE_SIZE, 0, &p);
            *map = static_cast<uint8_t *>(p);
        }
        return true;
    }
    Slot &slot() { return g.slots[static_cast<size_t>(g.cur)]; }

    std::deque<std::pair<uint64_t, std::function<void()>>> g_later;
    void retire(Slot &s)
    {
        if (!s.submitted)
            return;
        vkWaitForFences(g.dev, 1, &s.fence, VK_TRUE, 5000000000ull);
        s.submitted = false;
        g.completed = std::max(g.completed, s.serial);
        if (s.timed)
        {
            uint64_t t[2] = {};
            if (vkGetQueryPoolResults(g.dev, s.queries, 0, 2, sizeof(t), t, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] > t[0])
            {
                g_stats.gpu += (t[1] - t[0]) * g.props.limits.timestampPeriod * 1e-6;
                ++g_stats.gpuFrames;
            }
            s.timed = false;
        }
        if (!s.passRecs.empty())
        {
            std::vector<uint64_t> t(s.passQUsed);
            if (vkGetQueryPoolResults(g.dev, s.passQ, 0, s.passQUsed, t.size() * 8u, t.data(), sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
                for (const PassRec &r : s.passRecs)
                {
                    if (t[r.q + 1u] < t[r.q])
                        continue;
                    PassAgg &a = g_passAgg[r.stereo ? r.ord : 1000u + std::min<uint32_t>(r.ord, 999u)];
                    a.ms += (t[r.q + 1u] - t[r.q]) * g.props.limits.timestampPeriod * 1e-6;
                    ++a.n;
                    a.draws += r.draws;
                    a.fdm += r.fdm;
                    a.w = r.w, a.h = r.h, a.mv = r.mv, a.depth = r.depth, a.label = r.label;
                }
            s.passRecs.clear();
        }
        s.passQUsed = 0;
        while (!g_later.empty() && g_later.front().first <= g.completed)
        {
            auto f = std::move(g_later.front().second);
            g_later.pop_front();
            f();
        }
        s.ringUsed = 0;
        for (auto &c : s.staging)
            c.used = 0;
    }
    // Run once the work recorded or submitted so far is done.
    void later(std::function<void()> f) { g_later.push_back({g.serial, std::move(f)}); }
    VkCommandBuffer cmd()
    {
        Slot &s = slot();
        if (!g.recording)
        {
            retire(s);
            vkResetFences(g.dev, 1, &s.fence);
            vkResetCommandBuffer(s.cmd, 0);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(s.cmd, &bi);
            g.recording = true;
            s.serial = ++g.serial;
            g_rec = Rec{};
            if (s.passQ)
                vkCmdResetQueryPool(s.cmd, s.passQ, 0, 512);
        }
        return s.cmd;
    }
    // The slot's upload command buffer (runs before everything recorded in cmd()).
    VkCommandBuffer preCmd()
    {
        cmd();
        Slot &s = slot();
        if (!s.preRecording)
        {
            vkResetCommandBuffer(s.pre, 0);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(s.pre, &bi);
            s.preRecording = true;
        }
        return s.pre;
    }
    // SOTC_VK_PASS_LOG=N: every N-th stereo frame, each rendering in order with what it draws into, how it opens, its
    // programs and the textures it reads ([vk-plog])
    bool g_plog = false;
    std::string g_plogLine, g_plogBetween;
    uint32_t g_plogLabel = ~0u;
    std::vector<GLuint> g_plogReads;
    std::string plogName(GLuint name);
    void plogNote(GLuint name, const char *what)
    {
        if (g_plog)
            g_plogBetween += std::string(" [") + what + " " + plogName(name) + "]";
    }
    std::map<std::string, uint64_t> g_ends; // renderings ended, by why ([vk] lines)
    void endRendering(const char *why = "the pass changes")
    {
        if (g_rec.rendering)
        {
            ++g_ends[why];
            vkCmdEndRendering(slot().cmd);
            g_rec.rendering = false;
            if (g_plog && !g_plogLine.empty())
            {
                std::fprintf(stderr, "[vk-plog] %s; %u draws (%s)\n", g_plogLine.c_str(), g_rec.draws, why);
                g_plogLine.clear();
            }
            if (g_rec.ord < 256u)
                g_lastDraws[g_rec.ord] = g_rec.draws;
            if (g_rec.passRec >= 0)
            {
                Slot &s = slot();
                vkCmdWriteTimestamp(s.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s.passQ, s.passRecs[static_cast<size_t>(g_rec.passRec)].q + 1u);
                s.passRecs[static_cast<size_t>(g_rec.passRec)].draws = g_rec.draws;
                g_rec.passRec = -1;
            }
        }
    }
    // A clear of one layer of a two-layer eye target that drew nothing, held back (SOTC_VK_FOLD): the multiview rendering
    // that follows on both layers takes the pair as its load ops, so the eye targets aren't cleared by renderings of their
    // own per layer and then loaded. Anything else that comes first gets the clears as commands of their own (flushClears).
    struct HeldClear
    {
        Tex *o = nullptr;
        uint32_t layer = 0;
        bool depth = false; // depth and stencil (both, as GL cleared them), else colour
        VkClearValue v{};
    };
    std::vector<HeldClear> g_held;
    uint64_t g_heldFolded = 0, g_heldFlushed = 0; // ([vk] lines)
    bool foldOn()
    {
        static const bool on = !std::getenv("SOTC_VK_FOLD") || std::atoi(std::getenv("SOTC_VK_FOLD")) != 0;
        return on;
    }
    void barrier();
    void flushClears();
    void barrier()
    {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }
    void submit(bool wait)
    {
        if (!g.recording)
            return;
        Slot &s = slot();
        endRendering("a submission");
        flushClears();
        vkEndCommandBuffer(s.cmd);
        VkCommandBuffer both[2] = {s.pre, s.cmd};
        if (s.preRecording)
        {
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            vkCmdPipelineBarrier(s.pre, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
            vkEndCommandBuffer(s.pre);
            s.preRecording = false;
        }
        else
            both[0] = s.cmd;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = both[0] == s.pre ? 2u : 1u;
        si.pCommandBuffers = both;
        vkQueueSubmit(g.queue, 1, &si, s.fence);
        s.submitted = true;
        g.recording = false;
        if (wait)
            retire(s);
        g.cur = (g.cur + 1) % static_cast<int>(g.slots.size());
    }
    uint8_t *stage(size_t bytes, VkBuffer &buf, VkDeviceSize &off)
    {
        cmd();
        Slot &s = slot();
        bytes = (bytes + 15u) & ~size_t(15);
        for (auto &c : s.staging)
            if (c.size - c.used >= bytes)
            {
                buf = c.buf, off = c.used;
                uint8_t *p = c.map + c.used;
                c.used += bytes;
                return p;
            }
        Slot::Chunk c;
        c.size = std::max<size_t>(bytes, 4u << 20);
        if (!makeBuffer(c.size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, c.buf, c.mem, &c.map))
            return nullptr;
        c.used = bytes;
        s.staging.push_back(c);
        buf = c.buf, off = 0;
        return c.map;
    }

    VkFormat vkFormat(GLenum internal)
    {
        switch (internal)
        {
        case GL_RGBA:
        case GL_RGBA8:
            return VK_FORMAT_R8G8B8A8_UNORM;
        case GL_DEPTH32F_STENCIL8:
            return VK_FORMAT_D32_SFLOAT_S8_UINT;
        case GL_DEPTH24_STENCIL8:
            return VK_FORMAT_D24_UNORM_S8_UINT;
        case GL_RGBA32F:
            return VK_FORMAT_R32G32B32A32_SFLOAT;
        default:
            return VK_FORMAT_UNDEFINED;
        }
    }
    bool isDepth(VkFormat f) { return f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT; }
    void flushClears()
    {
        if (g_held.empty())
            return;
        barrier();
        for (const HeldClear &h : g_held)
        {
            if (!h.o || !h.o->image)
                continue;
            if (h.depth)
            {
                const VkImageSubresourceRange r{VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, h.layer, 1};
                vkCmdClearDepthStencilImage(cmd(), h.o->image, VK_IMAGE_LAYOUT_GENERAL, &h.v.depthStencil, 1, &r);
            }
            else
            {
                const VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, h.layer, 1};
                vkCmdClearColorImage(cmd(), h.o->image, VK_IMAGE_LAYOUT_GENERAL, &h.v.color, 1, &r);
            }
            ++g_heldFlushed;
        }
        g_held.clear();
    }

    uint64_t g_imageEpoch = 1; // bumped whenever an image or slot goes (every texture's last slot then looked up again)
    void releaseSlots(Tex &t);
    void freeImage(Tex &t)
    {
        ++g_imageEpoch;
        releaseSlots(t);
        if (!t.image || t.foreign)
            return;
        VkImage im = t.image;
        VkDeviceMemory mem = t.mem;
        VkImageView v[3] = {t.sampleView, t.attachView, t.mvView};
        later([im, mem, v]
              {
                  for (VkImageView x : v)
                      if (x)
                          vkDestroyImageView(g.dev, x, nullptr);
                  vkDestroyImage(g.dev, im, nullptr);
                  vkFreeMemory(g.dev, mem, nullptr);
              });
        t.image = VK_NULL_HANDLE, t.mem = VK_NULL_HANDLE, t.sampleView = t.attachView = t.mvView = VK_NULL_HANDLE;
        ++t.gen;
    }
    // The texture's Vulkan image as GL last specified it (made at the first need).
    bool makeImage(Tex &t)
    {
        if (t.image)
            return true;
        if (!g.ready || t.view || t.target == GL_TEXTURE_BUFFER || !t.w || !t.h)
            return false;
        t.fmt = vkFormat(t.internal);
        if (t.fmt == VK_FORMAT_UNDEFINED)
            return false;
        t.vkLevels = std::max<uint32_t>(1u, std::max(t.levels, t.levelsHint));
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = t.fmt;
        ci.extent = {t.w, t.h, 1};
        ci.mipLevels = t.vkLevels;
        ci.arrayLayers = t.layers;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                   (isDepth(t.fmt) ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(g.dev, &ci, nullptr, &t.image) != VK_SUCCESS)
        {
            t.image = VK_NULL_HANDLE;
            return false;
        }
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(g.dev, t.image, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = memType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (vkAllocateMemory(g.dev, &ai, nullptr, &t.mem) != VK_SUCCESS)
        {
            vkDestroyImage(g.dev, t.image, nullptr);
            t.image = VK_NULL_HANDLE;
            return false;
        }
        vkBindImageMemory(g.dev, t.image, t.mem, 0);
        // everything in GENERAL from here on (a new image: nothing recorded uses it yet, so ahead of it all)
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = t.image;
        b.subresourceRange = {static_cast<VkImageAspectFlags>(isDepth(t.fmt) ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) : VK_IMAGE_ASPECT_COLOR_BIT), 0,
                              t.vkLevels, 0, t.layers};
        b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(preCmd(), VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        return true;
    }
    Tex *texOf(GLuint name)
    {
        auto it = g_tex.find(name);
        return it == g_tex.end() ? nullptr : &it->second;
    }
    std::string plogName(GLuint name)
    {
        const Tex *t = texOf(name);
        if (t && t->view)
            return std::to_string(name) + "=" + std::to_string(t->orig) + "L" + std::to_string(t->layer);
        return std::to_string(name);
    }
    // The texture that owns the image (a view's original).
    Tex *imageOf(GLuint name, uint32_t &layer)
    {
        Tex *t = texOf(name);
        layer = 0;
        if (t && t->view)
        {
            layer = t->layer;
            t = texOf(t->orig);
        }
        if (!t || !makeImage(*t))
            return nullptr;
        return t;
    }
    VkImageView makeView(VkImage image, VkFormat fmt, VkImageViewType type, uint32_t baseLevel, uint32_t levels, uint32_t baseLayer, uint32_t layers, VkImageAspectFlags aspect)
    {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = image;
        vi.viewType = type;
        vi.format = fmt;
        vi.subresourceRange = {aspect, baseLevel, levels, baseLayer, layers};
        VkImageView v = VK_NULL_HANDLE;
        vkCreateImageView(g.dev, &vi, nullptr, &v);
        return v;
    }
    // A view for sampling (kind 0: 2D, 1: 2D array, 3: the stencil as 2D) of a GL texture name.
    VkImageView sampleViewOf(GLuint name, int kind, Tex *&owner)
    {
        Tex *t = texOf(name);
        if (!t)
            return VK_NULL_HANDLE;
        uint32_t layer = 0;
        Tex *o = imageOf(name, layer);
        owner = o;
        if (!o)
            return VK_NULL_HANDLE;
        const bool depth = isDepth(o->fmt);
        const VkImageAspectFlags aspect = kind == 3 ? VK_IMAGE_ASPECT_STENCIL_BIT : depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        if (kind == 1)
        {
            if (!o->sampleView || o->layers < 2)
                o->sampleView = o->sampleView ? o->sampleView : makeView(o->image, o->fmt, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 0, o->vkLevels, 0, o->layers, aspect);
            return o->sampleView;
        }
        if (t->view) // a layer of an array: its own 2D view
        {
            if (!t->sampleView)
                t->sampleView = makeView(o->image, o->fmt, VK_IMAGE_VIEW_TYPE_2D, 0, 1, layer, 1, aspect);
            return t->sampleView;
        }
        if (!o->sampleView)
            o->sampleView = makeView(o->image, o->fmt, o->layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D, 0, o->vkLevels, 0, o->layers, aspect);
        return o->sampleView;
    }
    VkFilter filterOf(GLint f) { return (f == GL_NEAREST || f == GL_NEAREST_MIPMAP_NEAREST || f == GL_NEAREST_MIPMAP_LINEAR) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR; }
    VkSamplerAddressMode wrapOf(GLint w)
    {
        return w == GL_CLAMP_TO_EDGE ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : w == GL_MIRRORED_REPEAT ? VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT : VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
    uint64_t samplerKey(const Tex &t, uint32_t levels)
    {
        return static_cast<uint64_t>(t.minF & 0xFFFF) | (static_cast<uint64_t>(t.magF & 0xFFFF) << 16) | (static_cast<uint64_t>(t.wrapS & 0xFFFF) << 32) |
               (static_cast<uint64_t>(t.wrapT & 0xFFFF) << 48) ^ (static_cast<uint64_t>(std::min<uint32_t>(levels, static_cast<uint32_t>(std::max(t.maxLevel, 0)) + 1u)) * 0x9E3779B97F4A7C15ull);
    }
    VkSampler samplerFor(const Tex &t, uint32_t levels)
    {
        const uint64_t key = samplerKey(t, levels);
        auto it = g.samplers.find(key);
        if (it != g.samplers.end())
            return it->second;
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = filterOf(t.magF);
        si.minFilter = filterOf(t.minF);
        const bool mip = t.minF != GL_NEAREST && t.minF != GL_LINEAR;
        si.mipmapMode = (t.minF == GL_LINEAR_MIPMAP_LINEAR || t.minF == GL_NEAREST_MIPMAP_LINEAR) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = wrapOf(t.wrapS);
        si.addressModeV = wrapOf(t.wrapT);
        si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.minLod = 0.0f;
        si.maxLod = mip ? static_cast<float>(std::min<int>(t.maxLevel, static_cast<int>(levels) - 1)) : 0.0f;
        VkSampler s = VK_NULL_HANDLE;
        vkCreateSampler(g.dev, &si, nullptr, &s);
        g.samplers[key] = s;
        return s;
    }
    uint32_t allocSlot(int kind)
    {
        if (!g.freeSlots[kind].empty())
        {
            const uint32_t s = g.freeSlots[kind].back();
            g.freeSlots[kind].pop_back();
            return s;
        }
        if (g.nextSlot[kind] >= Vk::kCap[kind])
            return ~0u;
        return g.nextSlot[kind]++;
    }
    // The bindless slot of a GL texture bound for a sampler of `kind`.
    uint32_t slotFor(GLuint name, int kind)
    {
        Tex *t = texOf(name);
        if (!t)
            return ~0u;
        if (kind == 2)
        {
            if (t->target != GL_TEXTURE_BUFFER || !t->buffer)
                return ~0u;
            auto bi = g_buf.find(t->buffer);
            if (bi == g_buf.end() || !bi->second.buf)
                return ~0u;
            Buf &b = bi->second;
            b.lastUse = g.serial;
            const uint64_t key = (static_cast<uint64_t>(name) << 32) ^ (b.gen * 0x100000001B3ull) ^ 0xB0FF;
            auto it = g.slotOf.find(key);
            if (it != g.slotOf.end())
                return it->second;
            VkBufferViewCreateInfo vi{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
            vi.buffer = b.buf;
            vi.format = vkFormat(t->internal);
            vi.range = VK_WHOLE_SIZE;
            VkBufferView view = VK_NULL_HANDLE;
            if (vkCreateBufferView(g.dev, &vi, nullptr, &view) != VK_SUCCESS)
                return ~0u;
            const uint32_t s = allocSlot(2);
            if (s == ~0u)
                return s;
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = g.set0;
            w.dstBinding = 2;
            w.dstArrayElement = s;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
            w.pTexelBufferView = &view;
            vkUpdateDescriptorSets(g.dev, 1, &w, 0, nullptr);
            g.slotOf[key] = s;
            t->slots.push_back({key, 2});
            return s;
        }
        if (t->fastEpoch[kind] == g_imageEpoch)
            return t->fastSlot[kind];
        Tex *owner = nullptr;
        const VkImageView view = sampleViewOf(name, kind, owner);
        t->fastOwner = owner;
        if (!view || !owner)
            return ~0u;
        // the sampler state is the bound name's (a view keeps its own parameters)
        const uint64_t skey = samplerKey(*t, owner->vkLevels);
        const uint64_t key = (static_cast<uint64_t>(name) * 0x9E3779B97F4A7C15ull) ^ (owner->gen * 0xC2B2AE3D27D4EB4Full) ^ (t->gen * 0x165667B19E3779F9ull) ^ skey ^
                             static_cast<uint64_t>(kind);
        auto it = g.slotOf.find(key);
        if (it != g.slotOf.end())
        {
            t->fastSlot[kind] = it->second, t->fastEpoch[kind] = g_imageEpoch;
            return it->second;
        }
        const uint32_t s = allocSlot(kind);
        if (s == ~0u)
            return s;
        t->fastSlot[kind] = s, t->fastEpoch[kind] = g_imageEpoch;
        VkDescriptorImageInfo ii{};
        ii.sampler = samplerFor(*t, owner->vkLevels);
        ii.imageView = view;
        ii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = g.set0;
        w.dstBinding = static_cast<uint32_t>(kind);
        w.dstArrayElement = s;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &ii;
        vkUpdateDescriptorSets(g.dev, 1, &w, 0, nullptr);
        g.slotOf[key] = s;
        t->slots.push_back({key, kind});
        return s;
    }
    // A name's bindless slots given back once the frames using them are done.
    void releaseSlots(Tex &t)
    {
        for (const auto &[key, kind] : t.slots)
        {
            auto it = g.slotOf.find(key);
            if (it == g.slotOf.end())
                continue;
            const uint32_t s = it->second;
            const int k = kind;
            g.slotOf.erase(it);
            later([s, k] { g.freeSlots[k].push_back(s); });
        }
        t.slots.clear();
    }

    uint64_t hashOf(const void *data, size_t n)
    {
        uint64_t h = 1469598103934665603ull;
        const uint8_t *p = static_cast<const uint8_t *>(data);
        for (size_t i = 0; i < n; ++i)
            h = (h ^ p[i]) * 1099511628211ull;
        return h;
    }
    const std::string &cacheDir();
    XrVk g_xr;
    bool init()
    {
        if (g.ready || g.failed)
            return g.ready;
        g.failed = true;
        g.lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!g.lib)
        {
            std::fprintf(stderr, "[vk] no libvulkan.so.1: off\n");
            return false;
        }
        vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(g.lib, "vkGetInstanceProcAddr"));
        vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(vkGetInstanceProcAddr(nullptr, "vkCreateInstance"));
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "celosia";
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        const bool viaXr = g_xr.createInstance != nullptr;
        if (viaXr ? !g_xr.createInstance(&ici, reinterpret_cast<void *>(vkGetInstanceProcAddr), reinterpret_cast<void **>(&g.instance))
                  : (!vkCreateInstance || vkCreateInstance(&ici, nullptr, &g.instance) != VK_SUCCESS))
        {
            std::fprintf(stderr, "[vk] the Vulkan instance wasn't made%s: off\n", viaXr ? " (through OpenXR)" : "");
            return false;
        }
#define VKGL_LOADI(f) f = reinterpret_cast<PFN_##f>(vkGetInstanceProcAddr(g.instance, #f));
        VKGL_FNS(VKGL_LOADI)
        uint32_t n = 0;
        vkEnumeratePhysicalDevices(g.instance, &n, nullptr);
        if (!n)
            return false;
        std::vector<VkPhysicalDevice> devs(n);
        vkEnumeratePhysicalDevices(g.instance, &n, devs.data());
        g.phys = devs[0];
        if (viaXr && !g_xr.physicalDevice(reinterpret_cast<void *>(g.instance), reinterpret_cast<void **>(&g.phys)))
            return false;
        vkGetPhysicalDeviceProperties(g.phys, &g.props);
        vkGetPhysicalDeviceMemoryProperties(g.phys, &g.memProps);
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qf(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(g.phys, &qn, qf.data());
        for (uint32_t i = 0; i < qn; ++i)
            if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
            {
                g.family = i;
                break;
            }
        uint32_t en = 0;
        vkEnumerateDeviceExtensionProperties(g.phys, nullptr, &en, nullptr);
        std::vector<VkExtensionProperties> exts(en);
        vkEnumerateDeviceExtensionProperties(g.phys, nullptr, &en, exts.data());
        bool clipControl = false, fdmExt = false;
        for (const auto &e : exts)
        {
            clipControl |= std::strcmp(e.extensionName, VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME) == 0;
            fdmExt |= std::strcmp(e.extensionName, VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME) == 0;
        }
        {
            // What a merged world pass could read its own depth with (logged once; none of them used yet)
            std::string have;
            for (const char *want : {"VK_EXT_attachment_feedback_loop_layout", "VK_EXT_attachment_feedback_loop_dynamic_state", "VK_KHR_dynamic_rendering_local_read",
                                     "VK_EXT_rasterization_order_attachment_access", "VK_ARM_rasterization_order_attachment_access", "VK_EXT_shader_tile_image",
                                     "VK_QCOM_tile_properties", "VK_EXT_multisampled_render_to_single_sampled"})
            {
                bool found = false;
                for (const auto &e : exts)
                    found |= std::strcmp(e.extensionName, want) == 0;
                have += std::string(" ") + want + (found ? " yes;" : " no;");
            }
            std::fprintf(stderr, "[vk] device %s, driver %u.%u.%u (TU_DEBUG %s):%s\n", g.props.deviceName, VK_VERSION_MAJOR(g.props.driverVersion), VK_VERSION_MINOR(g.props.driverVersion),
                         VK_VERSION_PATCH(g.props.driverVersion), std::getenv("TU_DEBUG") ? std::getenv("TU_DEBUG") : "unset", have.c_str());
        }
        if (!clipControl)
        {
            std::fprintf(stderr, "[vk] no VK_EXT_depth_clip_control: off\n");
            return false;
        }
        VkPhysicalDeviceDepthClipControlFeaturesEXT clip{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT};
        clip.depthClipControl = VK_TRUE;
        // Foveation (SOTC_VR_FOVEATION above 0, presenting): fragment density maps on non-subsampled targets (the
        // renderer samples its targets afterwards), a map layer per view of the multiview passes.
        VkPhysicalDeviceFragmentDensityMapFeaturesEXT fdmf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_FEATURES_EXT};
        g_fov.wanted = viaXr && fovLevelEnv() > 0;
        if (g_fov.wanted && fdmExt)
        {
            VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            q.pNext = &fdmf;
            vkGetPhysicalDeviceFeatures2(g.phys, &q);
            fdmf.pNext = nullptr;
            fdmf.fragmentDensityMapDynamic = VK_FALSE;
            VkPhysicalDeviceFragmentDensityMapPropertiesEXT fp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_DENSITY_MAP_PROPERTIES_EXT};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            p2.pNext = &fp;
            vkGetPhysicalDeviceProperties2(g.phys, &p2);
            // a linear R8G8 map with a layer per eye (Turnip reads it on the CPU; it doesn't set the format bit)
            VkImageFormatProperties ifp{};
            const VkResult lr = vkGetPhysicalDeviceImageFormatProperties(g.phys, VK_FORMAT_R8G8_UNORM, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_LINEAR,
                                                                         VK_IMAGE_USAGE_FRAGMENT_DENSITY_MAP_BIT_EXT, 0, &ifp);
            g_fov.layers = lr == VK_SUCCESS ? std::min<uint32_t>(2u, ifp.maxArrayLayers) : 0u;
            const bool texels = fp.minFragmentDensityTexelSize.width <= 32 && fp.minFragmentDensityTexelSize.height <= 32 &&
                                fp.maxFragmentDensityTexelSize.width >= 32 && fp.maxFragmentDensityTexelSize.height >= 32;
            g_fov.available = fdmf.fragmentDensityMap && fdmf.fragmentDensityMapNonSubsampledImages && texels && g_fov.layers >= 1;
            bool layeredExt = false, offsetExt = false;
            for (const auto &e : exts)
            {
                layeredExt |= std::strcmp(e.extensionName, "VK_VALVE_fragment_density_map_layered") == 0;
                offsetExt |= std::strcmp(e.extensionName, "VK_EXT_fragment_density_map_offset") == 0 || std::strcmp(e.extensionName, "VK_QCOM_fragment_density_map_offset") == 0;
            }
            std::fprintf(stderr, "[vk-fov] density maps: feature %d, non-subsampled %d, texels %ux%u to %ux%u, linear R8G8 %s (layers up to %u), "
                                 "invocations %d; VALVE layered %s, offset %s: foveation %s\n",
                         fdmf.fragmentDensityMap, fdmf.fragmentDensityMapNonSubsampledImages, fp.minFragmentDensityTexelSize.width, fp.minFragmentDensityTexelSize.height,
                         fp.maxFragmentDensityTexelSize.width, fp.maxFragmentDensityTexelSize.height, lr == VK_SUCCESS ? "yes" : "no", lr == VK_SUCCESS ? ifp.maxArrayLayers : 0u,
                         fp.fragmentDensityInvocations, layeredExt ? "offered" : "not offered", offsetExt ? "offered" : "not offered", g_fov.available ? "on" : "off");
        }
        else if (g_fov.wanted)
            std::fprintf(stderr, "[vk-fov] no VK_EXT_fragment_density_map: foveation off\n");
        if (g_fov.available)
            clip.pNext = &fdmf;
        VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        f13.pNext = &clip;
        f13.dynamicRendering = VK_TRUE;
        VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        f12.pNext = &f13;
        f12.descriptorIndexing = VK_TRUE;
        f12.runtimeDescriptorArray = VK_TRUE;
        f12.descriptorBindingPartiallyBound = VK_TRUE;
        f12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
        f12.descriptorBindingUniformTexelBufferUpdateAfterBind = VK_TRUE;
        f12.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
        VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
        f11.pNext = &f12;
        f11.multiview = VK_TRUE;
        VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        f2.pNext = &f11;
        f2.features.depthClamp = VK_TRUE;
        const float prio = 1.0f;
        VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qi.queueFamilyIndex = g.family;
        qi.queueCount = 1;
        qi.pQueuePriorities = &prio;
        const char *dext[] = {VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME, VK_EXT_FRAGMENT_DENSITY_MAP_EXTENSION_NAME};
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dci.pNext = &f2;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qi;
        dci.enabledExtensionCount = g_fov.available ? 2u : 1u;
        dci.ppEnabledExtensionNames = dext;
        const VkResult dr = viaXr ? (g_xr.createDevice(reinterpret_cast<void *>(g.phys), &dci, reinterpret_cast<void *>(vkGetInstanceProcAddr), reinterpret_cast<void **>(&g.dev))
                                         ? VK_SUCCESS
                                         : VK_ERROR_INITIALIZATION_FAILED)
                                  : vkCreateDevice(g.phys, &dci, nullptr, &g.dev);
        if (dr != VK_SUCCESS)
        {
            std::fprintf(stderr, "[vk] vkCreateDevice failed (%d): off\n", static_cast<int>(dr));
            return false;
        }
#define VKGL_LOADD(f) f = reinterpret_cast<PFN_##f>(vkGetDeviceProcAddr(g.dev, #f));
        VKGL_DFNS(VKGL_LOADD)
        vkGetDeviceQueue(g.dev, g.family, 0, &g.queue);
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = g.family;
        vkCreateCommandPool(g.dev, &pci, nullptr, &g.pool);
        g.ringAlign = static_cast<uint32_t>(std::max<VkDeviceSize>(g.props.limits.minUniformBufferOffsetAlignment, 16));
        // set 0: the bindless textures; set 1: the default uniform block (dynamic offset into the ring)
        {
            VkDescriptorSetLayoutBinding b[4]{};
            VkDescriptorBindingFlags fl[4]{};
            const VkDescriptorType types[4] = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                               VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER};
            for (uint32_t i = 0; i < 4; ++i)
            {
                b[i].binding = i;
                b[i].descriptorType = types[i];
                b[i].descriptorCount = Vk::kCap[i];
                b[i].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
                fl[i] = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
            }
            VkDescriptorSetLayoutBindingFlagsCreateInfo bf{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
            bf.bindingCount = 4;
            bf.pBindingFlags = fl;
            VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            li.pNext = &bf;
            li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
            li.bindingCount = 4;
            li.pBindings = b;
            if (vkCreateDescriptorSetLayout(g.dev, &li, nullptr, &g.setLayout0) != VK_SUCCESS)
                return false;
            VkDescriptorSetLayoutBinding u{};
            u.binding = 0;
            u.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            u.descriptorCount = 1;
            u.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
            VkDescriptorSetLayoutCreateInfo l1{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            l1.bindingCount = 1;
            l1.pBindings = &u;
            vkCreateDescriptorSetLayout(g.dev, &l1, nullptr, &g.setLayout1);
            VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, Vk::kCap[0] + Vk::kCap[1] + Vk::kCap[3]},
                                          {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, Vk::kCap[2]},
                                          {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 16}};
            VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            dp.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
            dp.maxSets = 17;
            dp.poolSizeCount = 3;
            dp.pPoolSizes = ps;
            if (vkCreateDescriptorPool(g.dev, &dp, nullptr, &g.dpool) != VK_SUCCESS)
                return false;
            VkDescriptorSetAllocateInfo da{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            da.descriptorPool = g.dpool;
            da.descriptorSetCount = 1;
            da.pSetLayouts = &g.setLayout0;
            if (vkAllocateDescriptorSets(g.dev, &da, &g.set0) != VK_SUCCESS)
                return false;
            VkDescriptorSetLayout l3[16];
            for (VkDescriptorSetLayout &l : l3)
                l = g.setLayout1;
            da.descriptorSetCount = 16;
            da.pSetLayouts = l3;
            if (vkAllocateDescriptorSets(g.dev, &da, g.set1) != VK_SUCCESS)
                return false;
            VkPushConstantRange pc{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
            VkDescriptorSetLayout sets[2] = {g.setLayout0, g.setLayout1};
            VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            pl.setLayoutCount = 2;
            pl.pSetLayouts = sets;
            pl.pushConstantRangeCount = 1;
            pl.pPushConstantRanges = &pc;
            vkCreatePipelineLayout(g.dev, &pl, nullptr, &g.layout);
        }
        for (int i = 0; i < static_cast<int>(g.slots.size()); ++i)
        {
            Slot &s = g.slots[static_cast<size_t>(i)];
            VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            ai.commandPool = g.pool;
            ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            ai.commandBufferCount = 1;
            vkAllocateCommandBuffers(g.dev, &ai, &s.cmd);
            vkAllocateCommandBuffers(g.dev, &ai, &s.pre);
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            vkCreateFence(g.dev, &fi, nullptr, &s.fence);
            VkQueryPoolCreateInfo qp{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qp.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qp.queryCount = 2;
            vkCreateQueryPool(g.dev, &qp, nullptr, &s.queries);
            if (passTimes())
            {
                qp.queryCount = 512;
                vkCreateQueryPool(g.dev, &qp, nullptr, &s.passQ);
            }
            if (!makeBuffer(Vk::kRingBytes, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, s.ring, s.ringMem, &s.ringMap))
                return false;
            VkDescriptorBufferInfo bi{s.ring, 0, std::min<VkDeviceSize>(65536u, g.props.limits.maxUniformBufferRange)};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = g.set1[i];
            w.dstBinding = 0;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            w.pBufferInfo = &bi;
            vkUpdateDescriptorSets(g.dev, 1, &w, 0, nullptr);
        }
        uint8_t *zp = nullptr;
        if (!makeBuffer(64, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, g.zero, g.zeroMem, &zp))
            return false;
        const float z[4] = {0, 0, 0, 1};
        std::memcpy(zp, z, sizeof z);
        glslang::InitializeProcess();
        {
            // the pipelines' driver cache from the last run (made again from nothing when it doesn't fit this driver)
            std::vector<uint8_t> d;
            if (!cacheDir().empty())
                if (FILE *f = std::fopen((cacheDir() + "/pipelines.bin").c_str(), "rb"))
                {
                    uint8_t buf[65536];
                    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;)
                        d.insert(d.end(), buf, buf + n);
                    std::fclose(f);
                }
            VkPipelineCacheCreateInfo pc{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
            pc.initialDataSize = d.size();
            pc.pInitialData = d.empty() ? nullptr : d.data();
            if (vkCreatePipelineCache(g.dev, &pc, nullptr, &g.pipeCache) != VK_SUCCESS)
            {
                pc.initialDataSize = 0, pc.pInitialData = nullptr;
                vkCreatePipelineCache(g.dev, &pc, nullptr, &g.pipeCache);
            }
            std::fprintf(stderr, "[vk] pipeline cache: %zu bytes from the last run\n", d.size());
        }
        g.ready = true;
        g.failed = false;
        std::fprintf(stderr, "[vk] Vulkan on %s (API %u.%u.%u), the world passes replayed on it (%s)\n", g.props.deviceName, VK_API_VERSION_MAJOR(g.props.apiVersion),
                     VK_API_VERSION_MINOR(g.props.apiVersion), VK_API_VERSION_PATCH(g.props.apiVersion), g_mode == Mode::Check ? "check" : g_mode == Mode::Timing ? "timing: GL draws only the effects" : "shadow");
        // the textures and buffers made before the device: their images come at their first use; the buffers now
        for (auto &[name, b] : g_buf)
            (void)name, (void)b;
        return true;
    }

    // ---- buffers ----
    Buf *bufBound(GLenum target)
    {
        GLuint name = 0;
        switch (target)
        {
        case GL_ARRAY_BUFFER:
            name = g_bufBind[0];
            break;
        case GL_ELEMENT_ARRAY_BUFFER:
            name = g_vao[g_curVao].elements;
            break;
        case GL_TEXTURE_BUFFER:
            name = g_bufBind[2];
            break;
        case GL_COPY_READ_BUFFER:
            name = g_bufBind[4];
            break;
        case GL_COPY_WRITE_BUFFER:
            name = g_bufBind[5];
            break;
        default:
            return nullptr;
        }
        if (!name)
            return nullptr;
        return &g_buf[name];
    }
    // Buffers let go (GL orphaning the frame's vertices every frame) are kept and handed out again once the GPU is done
    // with them, in power-of-two sizes, so a frame doesn't allocate and free device memory (the kernel's work, and its
    // stalls when memory is tight). Up to 256 MB kept.
    struct Recycled
    {
        VkBuffer buf;
        VkDeviceMemory mem;
        uint8_t *map;
    };
    std::multimap<size_t, Recycled> g_recycled;
    size_t g_recycledBytes = 0;
    uint64_t g_bufAllocs = 0, g_bufReused = 0;
    void bufAlloc(Buf &b, size_t size)
    {
        if (b.buf)
        {
            const Recycled r{b.buf, b.mem, b.map};
            const size_t cap = b.cap;
            later([r, cap]
                  {
                      if (cap && g_recycledBytes + cap <= (256u << 20))
                      {
                          g_recycled.insert({cap, r});
                          g_recycledBytes += cap;
                      }
                      else
                      {
                          vkDestroyBuffer(g.dev, r.buf, nullptr);
                          vkFreeMemory(g.dev, r.mem, nullptr);
                      }
                  });
            b.buf = VK_NULL_HANDLE, b.mem = VK_NULL_HANDLE, b.map = nullptr, b.cap = 0;
        }
        b.size = size;
        ++b.gen;
        if (!size)
            return;
        size_t cap = 4096;
        while (cap < size)
            cap <<= 1;
        auto it = g_recycled.find(cap);
        if (it != g_recycled.end())
        {
            b.buf = it->second.buf, b.mem = it->second.mem, b.map = it->second.map, b.cap = cap;
            g_recycledBytes -= cap;
            g_recycled.erase(it);
            ++g_bufReused;
            return;
        }
        ++g_bufAllocs;
        if (makeBuffer(cap, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                       b.buf, b.mem, &b.map))
            b.cap = cap;
    }

    // ---- programs ----
    std::string replaceAll(std::string s, const std::string &from, const std::string &to)
    {
        for (size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size()))
            s.replace(at, from.size(), to);
        return s;
    }
    // GL GLSL into Vulkan GLSL: multiview by gl_ViewIndex, the samplers from the bindless arrays by the push constants'
    // slots, the unnormalised byte colour read as integers.
    std::string toVulkan(std::string s, bool vertex, Program &p)
    {
        s = replaceAll(s, "#version 330 core", "#version 450 core"); // (the Vulkan extensions below want 450; nothing here reads differently)
        s = replaceAll(s, "#extension GL_OVR_multiview2 : require", "#extension GL_EXT_multiview : require");
        s = replaceAll(s, "layout(num_views = 2) in;", "");
        s = replaceAll(s, "gl_ViewID_OVR", "gl_ViewIndex");
        s = replaceAll(s, "gl_VertexID", "gl_VertexIndex"); // (the draws that read it start at vertex 0, as GL's)
        std::string defines;
        static const std::regex decl(R"(\n[ \t]*uniform[ \t]+(sampler2D|sampler2DArray|samplerBuffer|usampler2D)[ \t]+([^;]+);)");
        std::smatch m;
        std::string out;
        std::string rest = s;
        while (std::regex_search(rest, m, decl))
        {
            out += m.prefix().str() + "\n";
            const std::string type = m[1].str();
            const int kind = type == "sampler2D" ? 0 : type == "sampler2DArray" ? 1 : type == "samplerBuffer" ? 2 : 3;
            std::string names = m[2].str();
            size_t at = 0;
            while (at <= names.size())
            {
                size_t comma = names.find(',', at);
                std::string n = names.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
                n.erase(0, n.find_first_not_of(" \t"));
                n.erase(n.find_last_not_of(" \t") + 1);
                if (!n.empty())
                {
                    int k = -1;
                    for (size_t i = 0; i < p.samplers.size(); ++i)
                        if (p.samplers[i].name == n)
                            k = static_cast<int>(i);
                    if (k < 0)
                    {
                        k = static_cast<int>(p.samplers.size());
                        p.samplers.push_back({n, kind});
                    }
                    static const char *arr[4] = {"vkglS2D", "vkglS2DA", "vkglSB", "vkglU2D"};
                    defines += "#define " + n + " " + arr[kind] + "[vkglPC.t[" + std::to_string(k) + "]]\n";
                }
                if (comma == std::string::npos)
                    break;
                at = comma + 1;
            }
            rest = m.suffix().str();
        }
        s = out + rest;
        if (!vertex)
        {
            // The bloom mask from depth (mode 15) picks its depth texel at (i + 0.5) x size / (512, 448). At 896 rows (the
            // cinema's eyes) that's 2 i + 1 exactly, a texel boundary, and the row then depends on how it rounds. Vulkan
            // gets the exact value; GL (Zink) gets ((i + 0.5) x float(1 / 448)) x 896, which comes out just over for many
            // rows, and for the 122 rows from 192 on, 895 minus it then truncates to the row below (worked out offline
            // from GL's own pictures and depth: that reproduces them pixel for pixel; written as that product with
            // precise, Turnip still gave the exact value). So those rows are corrected by a table, made in float32 the
            // same way.
            const std::string from = "            ivec2 ip = ivec2(min(px.x, size.x - 1.0), min(size.y - 1.0 - px.y, size.y - 1.0));";
            if (s.find(from) != std::string::npos)
            {
                s = replaceAll(s, from, from + "\n            if (size.y == 896.0 && ((kVkglRows896[uint(at.y) >> 5u] >> (uint(at.y) & 31u)) & 1u) != 0u)\n"
                                                 "                ip.y -= 1; // (GL's rounding, above)");
                const size_t main = s.find("void main()");
                if (main != std::string::npos)
                    s.insert(main, "const uint kVkglRows896[14] = uint[14](0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, "
                                   "0xb366cd9bu, 0x1e3c78f1u, 0x3060c183u, 0xc3870c18u, 0x1c3870e1u, 0xe1c3870eu, 0x8f1e3c78u, 0x78f1e3c7u);\n");
            }
        }
        if (vertex)
            s = replaceAll(s, "layout(location = 2) in vec4 aColor;", "layout(location = 2) in uvec4 vkglColor;\n#define aColor vec4(vkglColor)");
        const std::string head = "#extension GL_EXT_nonuniform_qualifier : require\n";
        const std::string decls = "layout(set = 0, binding = 0) uniform sampler2D vkglS2D[];\nlayout(set = 0, binding = 1) uniform sampler2DArray vkglS2DA[];\n"
                                  "layout(set = 0, binding = 2) uniform samplerBuffer vkglSB[];\nlayout(set = 0, binding = 3) uniform usampler2D vkglU2D[];\n"
                                  "layout(push_constant) uniform VkglPC { uint t[8]; } vkglPC;\n" +
                                  defines;
        const size_t ver = s.find("#version");
        const size_t verEnd = ver == std::string::npos ? std::string::npos : s.find('\n', ver);
        if (verEnd == std::string::npos)
            return std::string();
        s.insert(verEnd + 1, head);
        // the declarations after the last #extension line
        size_t lastExt = s.rfind("#extension");
        size_t insertAt = s.find('\n', lastExt) + 1;
        s.insert(insertAt, decls);
        return s;
    }
    void defineOf(Program &p, const std::string &vs, const std::string &fs, std::string &vsOut, std::string &fsOut)
    {
        p.samplers.clear();
        vsOut = toVulkan(vs, true, p);
        fsOut = toVulkan(fs, false, p);
        // the defines for samplers the other stage named first: both stages get every define
        std::string all;
        static const char *arr[4] = {"vkglS2D", "vkglS2DA", "vkglSB", "vkglU2D"};
        for (size_t k = 0; k < p.samplers.size(); ++k)
            all += "#define " + p.samplers[k].name + " " + arr[p.samplers[k].kind] + "[vkglPC.t[" + std::to_string(k) + "]]\n";
        (void)all;
    }
    VkShaderModule module(const std::vector<unsigned int> &spv)
    {
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        ci.codeSize = spv.size() * 4u;
        ci.pCode = spv.data();
        VkShaderModule m = VK_NULL_HANDLE;
        vkCreateShaderModule(g.dev, &ci, nullptr, &m);
        return m;
    }
    int compsOf(int glType)
    {
        switch (glType)
        {
        case GL_FLOAT:
        case GL_INT:
        case GL_UNSIGNED_INT:
        case GL_BOOL:
            return 1;
        case GL_FLOAT_VEC2:
        case GL_INT_VEC2:
            return 2;
        case GL_FLOAT_VEC3:
        case GL_INT_VEC3:
            return 3;
        case GL_FLOAT_MAT4:
            return 16;
        default:
            return 4;
        }
    }
    // ---- the disk caches (SOTC_VK_CACHE, default ~/.local/share/SotCFrameVR/vk-cache) ----
    const std::string &cacheDir()
    {
        static const std::string dir = []
        {
            std::string d;
            if (const char *e = std::getenv("SOTC_VK_CACHE"))
                d = e;
            else if (const char *h = std::getenv("HOME"))
                d = std::string(h) + "/.local/share/SotCFrameVR/vk-cache";
            if (!d.empty())
                mkdir(d.c_str(), 0755);
            return d;
        }();
        return dir;
    }
    std::string cachePath(uint64_t key)
    {
        char b[40];
        std::snprintf(b, sizeof b, "/%016llx.spv", static_cast<unsigned long long>(key));
        return cacheDir() + b;
    }
    bool readFile(const std::string &path, std::vector<uint8_t> &d)
    {
        FILE *f = std::fopen(path.c_str(), "rb");
        if (!f)
            return false;
        uint8_t buf[65536];
        for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;)
            d.insert(d.end(), buf, buf + n);
        std::fclose(f);
        return true;
    }
    void writeFile(const std::string &path, const std::vector<uint8_t> &d)
    {
        const std::string tmp = path + ".part";
        if (FILE *f = std::fopen(tmp.c_str(), "wb"))
        {
            const bool good = std::fwrite(d.data(), 1, d.size(), f) == d.size();
            std::fclose(f);
            if (good)
                std::rename(tmp.c_str(), path.c_str());
        }
    }
    bool loadCached(uint64_t key, Program &p)
    {
        std::vector<uint8_t> d;
        if (cacheDir().empty() || !readFile(cachePath(key), d))
            return false;
        size_t at = 0;
        auto u32 = [&](uint32_t &v)
        {
            if (at + 4 > d.size())
                return false;
            std::memcpy(&v, &d[at], 4);
            at += 4;
            return true;
        };
        uint32_t magic = 0, n = 0, block = 0;
        if (!u32(magic) || magic != 0x4C474B56u || !u32(block) || !u32(n))
            return false;
        std::vector<Uni> unis(n);
        for (Uni &x : unis)
        {
            uint32_t len = 0, o = 0, st = 0, c = 0, cm = 0;
            if (!u32(len) || at + len > d.size())
                return false;
            x.name.assign(reinterpret_cast<const char *>(&d[at]), len);
            at += len;
            if (!u32(o) || !u32(st) || !u32(c) || !u32(cm))
                return false;
            x.offset = static_cast<int>(o), x.stride = static_cast<int>(st), x.count = static_cast<int>(c), x.comps = static_cast<int>(cm);
        }
        std::vector<unsigned int> spv[2];
        for (auto &v : spv)
        {
            uint32_t words = 0;
            if (!u32(words) || at + words * 4ull > d.size())
                return false;
            v.resize(words);
            std::memcpy(v.data(), &d[at], words * 4ull);
            at += words * 4ull;
        }
        p.unis = std::move(unis);
        p.blockSize = block;
        p.vs = module(spv[0]);
        p.fs = module(spv[1]);
        return p.vs && p.fs;
    }
    void saveCached(uint64_t key, const Program &p, const std::vector<unsigned int> spv[2])
    {
        if (cacheDir().empty())
            return;
        std::vector<uint8_t> d;
        auto u32 = [&](uint32_t v)
        {
            const uint8_t *b = reinterpret_cast<const uint8_t *>(&v);
            d.insert(d.end(), b, b + 4);
        };
        u32(0x4C474B56u);
        u32(p.blockSize);
        u32(static_cast<uint32_t>(p.unis.size()));
        for (const Uni &x : p.unis)
        {
            u32(static_cast<uint32_t>(x.name.size()));
            d.insert(d.end(), x.name.begin(), x.name.end());
            u32(static_cast<uint32_t>(x.offset)), u32(static_cast<uint32_t>(x.stride)), u32(static_cast<uint32_t>(x.count)), u32(static_cast<uint32_t>(x.comps));
        }
        for (int i = 0; i < 2; ++i)
        {
            u32(static_cast<uint32_t>(spv[i].size()));
            const uint8_t *b = reinterpret_cast<const uint8_t *>(spv[i].data());
            d.insert(d.end(), b, b + spv[i].size() * 4u);
        }
        writeFile(cachePath(key), d);
    }
    void savePipelineCache()
    {
        if (!g.pipeCache || cacheDir().empty())
            return;
        size_t n = 0;
        vkGetPipelineCacheData(g.dev, g.pipeCache, &n, nullptr);
        std::vector<uint8_t> d(n);
        if (n && vkGetPipelineCacheData(g.dev, g.pipeCache, &n, d.data()) == VK_SUCCESS)
            writeFile(cacheDir() + "/pipelines.bin", d);
    }
    bool build(GLuint name, Program &p)
    {
        if (p.vk)
            return p.vk > 0;
        p.vk = -1;
        const double t0 = nowS();
        std::string vs, fs;
        for (GLuint s : p.shaders)
        {
            auto it = g_shader.find(s);
            if (it == g_shader.end())
                continue;
            (it->second.type == GL_VERTEX_SHADER ? vs : fs) = it->second.src;
        }
        if (vs.empty() || fs.empty())
            return false;
        // both stages' sampler names first (one ordinal each across the program), then the sources with every define
        p.samplers.clear();
        Program scratch;
        std::string v1 = toVulkan(vs, true, scratch), f1 = toVulkan(fs, false, scratch);
        p.samplers = scratch.samplers;
        Program again;
        again.samplers = p.samplers;
        std::string v2 = toVulkan(vs, true, again), f2 = toVulkan(fs, false, again);
        (void)v1, (void)f1;
        if (v2.empty() || f2.empty())
            return false;
        // The varyings matched by name as GL links them: each its own location, the same in both stages.
        {
            std::map<std::string, int> loc;
            static const std::regex var(R"(\n([ \t]*)((?:flat|noperspective|smooth)[ \t]+)?(in|out)[ \t]+(vec[234]|float|int|uint|ivec[234]|uvec[234])[ \t]+([^;\n(=]+);)");
            auto place = [&](std::string &s, bool vertex)
            {
                std::string out;
                std::string rest = s;
                std::smatch m;
                while (std::regex_search(rest, m, var))
                {
                    out += m.prefix().str();
                    const std::string dir = m[3].str();
                    const bool varying = vertex ? dir == "out" : dir == "in";
                    std::string names = m[5].str();
                    std::string lines;
                    size_t at = 0;
                    while (true)
                    {
                        const size_t comma = names.find(',', at);
                        std::string n = names.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
                        n.erase(0, n.find_first_not_of(" \t"));
                        n.erase(n.find_last_not_of(" \t") + 1);
                        if (!n.empty())
                        {
                            int l = 0;
                            if (varying)
                            {
                                auto it = loc.find(n);
                                if (it != loc.end())
                                    l = it->second;
                                else
                                {
                                    l = static_cast<int>(loc.size());
                                    loc[n] = l;
                                }
                            }
                            lines += "\n" + m[1].str() + "layout(location = " + std::to_string(l) + ") " + m[2].str() + dir + " " + m[4].str() + " " + n + ";";
                        }
                        if (comma == std::string::npos)
                            break;
                        at = comma + 1;
                    }
                    out += lines;
                    rest = m.suffix().str();
                }
                s = out + rest;
            };
            place(v2, true);
            place(f2, false);
        }
        // the vertex inputs (every one has its location in the sources)
        p.inputs.clear();
        static const std::regex in(R"(layout\(location = ([0-9]+)\) in ([a-z0-9]+) )");
        for (std::sregex_iterator it(v2.begin(), v2.end(), in), end; it != end; ++it)
            p.inputs.push_back({std::atoi((*it)[1].str().c_str()), (*it)[2].str()[0] == 'u' || (*it)[2].str()[0] == 'i'});
        if (std::getenv("SOTC_VK_DUMP_DEPTH"))
        {
            // (the check's depth dump: the bloom mask's texel line as compiled)
            const size_t at = f2.find("px = ");
            if (at != std::string::npos)
                std::fprintf(stderr, "[vk] program %u: %s\n", name, f2.substr(f2.rfind('\n', at) + 1, f2.find('\n', at) - f2.rfind('\n', at) - 1).c_str());
        }
        // SPIR-V and the uniform layout from the disk cache when these exact sources were built before
        const uint64_t key = hashOf(v2.data(), v2.size()) * 31u ^ hashOf(f2.data(), f2.size());
        if (loadCached(key, p))
        {
            p.block.assign(p.blockSize, 0);
            p.dirty = true;
            p.vk = 1;
            p.id = g_nextProgramId++;
            ++g_stats.progsCached;
            g_stats.progMs += (nowS() - t0) * 1e3;
            return true;
        }
        glslang::TShader vsh(EShLangVertex), fsh(EShLangFragment);
        glslang::TShader *sh[2] = {&vsh, &fsh};
        const std::string *src[2] = {&v2, &f2};
        for (int i = 0; i < 2; ++i)
        {
            const char *c = src[i]->c_str();
            sh[i]->setStrings(&c, 1);
            sh[i]->setEnvInput(glslang::EShSourceGlsl, i ? EShLangFragment : EShLangVertex, glslang::EShClientVulkan, 100);
            sh[i]->setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_2);
            sh[i]->setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_5);
            sh[i]->setEnvInputVulkanRulesRelaxed();
            sh[i]->setAutoMapLocations(true);
            sh[i]->setAutoMapBindings(true);
            sh[i]->setGlobalUniformSet(1);
            sh[i]->setGlobalUniformBinding(0);
            if (!sh[i]->parse(GetDefaultResources(), 450, false, static_cast<EShMessages>(EShMsgSpvRules | EShMsgVulkanRules)))
            {
                std::fprintf(stderr, "[vk] program %u: %s stage didn't compile: %s\n", name, i ? "fragment" : "vertex", sh[i]->getInfoLog());
                static int shown = 0;
                if (shown++ < 2)
                    std::fprintf(stderr, "[vk] its source:\n%s\n", src[i]->c_str());
                ++g_stats.progsFailed;
                return false;
            }
        }
        glslang::TProgram prog;
        prog.addShader(&vsh);
        prog.addShader(&fsh);
        if (!prog.link(static_cast<EShMessages>(EShMsgSpvRules | EShMsgVulkanRules)) || !prog.mapIO())
        {
            std::fprintf(stderr, "[vk] program %u didn't link: %s\n", name, prog.getInfoLog());
            ++g_stats.progsFailed;
            return false;
        }
        prog.buildReflection();
        p.unis.clear();
        p.blockSize = 0;
        for (int i = 0; i < prog.getNumUniformBlocks(); ++i)
        {
            const glslang::TObjectReflection &b = prog.getUniformBlock(i);
            if (b.name.find("gl_DefaultUniformBlock") != std::string::npos)
                p.blockSize = static_cast<uint32_t>(b.size);
        }
        for (int i = 0; i < prog.getNumUniformVariables(); ++i)
        {
            const glslang::TObjectReflection &u = prog.getUniform(i);
            if (u.offset < 0 || u.index < 0)
                continue;
            const glslang::TObjectReflection &b = prog.getUniformBlock(u.index);
            if (b.name.find("gl_DefaultUniformBlock") == std::string::npos)
                continue;
            Uni x;
            x.name = u.name;
            const size_t br = x.name.find('[');
            if (br != std::string::npos)
                x.name.resize(br);
            const size_t dot = x.name.rfind('.');
            if (dot != std::string::npos)
                x.name = x.name.substr(dot + 1);
            x.offset = u.offset;
            x.count = std::max(1, u.size);
            x.stride = u.arrayStride;
            x.comps = compsOf(u.glDefineType);
            p.unis.push_back(x);
        }
        p.block.assign(p.blockSize, 0);
        p.dirty = true;
        std::vector<unsigned int> spv[2];
        glslang::SpvOptions opt;
        opt.disableOptimizer = true;
        glslang::GlslangToSpv(*prog.getIntermediate(EShLangVertex), spv[0], &opt);
        glslang::GlslangToSpv(*prog.getIntermediate(EShLangFragment), spv[1], &opt);
        p.vs = module(spv[0]);
        p.fs = module(spv[1]);
        if (!p.vs || !p.fs)
            return false;
        saveCached(key, p, spv);
        p.vk = 1;
        p.id = g_nextProgramId++;
        ++g_stats.progsMade;
        g_stats.progMs += (nowS() - t0) * 1e3;
        return true;
    }
    // The program's default uniform block from its values, into this command buffer's ring.
    bool uniformsOf(Program &p, uint32_t &offset)
    {
        if (!p.blockSize)
        {
            offset = 0;
            return true;
        }
        Slot &s = slot();
        if (!p.dirty && p.ringSerial == s.serial)
        {
            offset = p.ringOffset;
            return true;
        }
        if (p.dirty)
        {
            std::fill(p.block.begin(), p.block.end(), 0);
            for (const Uni &u : p.unis)
            {
                auto it = p.vals.find(u.name);
                if (it == p.vals.end())
                    continue;
                const std::vector<uint32_t> &v = it->second;
                for (int e = 0; e < u.count && static_cast<size_t>(e) * 4u < v.size(); ++e)
                {
                    const int comps = std::min(u.comps, 4);
                    const size_t at = static_cast<size_t>(u.offset) + static_cast<size_t>(e) * static_cast<size_t>(u.stride);
                    if (at + comps * 4u <= p.block.size())
                        std::memcpy(p.block.data() + at, v.data() + e * 4, comps * 4u);
                }
            }
            p.dirty = false;
        }
        const uint32_t at = (s.ringUsed + g.ringAlign - 1u) & ~(g.ringAlign - 1u);
        if (at + p.blockSize > Vk::kRingBytes - 65536u)
            return false;
        std::memcpy(s.ringMap + at, p.block.data(), p.blockSize);
        s.ringUsed = at + p.blockSize;
        p.ringOffset = at;
        p.ringSerial = s.serial;
        offset = at;
        return true;
    }
    Program *curProgram()
    {
        auto it = g_prog.find(g_curProgram);
        return it == g_prog.end() ? nullptr : &it->second;
    }
    void setUniform(GLint loc, const uint32_t *words, int comps, int count)
    {
        Program *p = curProgram();
        if (!p || loc < 0)
            return;
        auto it = p->locName.upper_bound(loc);
        if (it == p->locName.begin())
            return;
        --it;
        const int elem = loc - it->first;
        std::vector<uint32_t> &v = p->vals[it->second];
        if (v.size() < static_cast<size_t>(elem + count) * 4u)
            v.resize(static_cast<size_t>(elem + count) * 4u, 0u);
        for (int e = 0; e < count; ++e)
            std::memcpy(&v[static_cast<size_t>(elem + e) * 4u], words + e * comps, static_cast<size_t>(comps) * 4u);
        p->dirty = true;
    }

    // ---- pipelines ----
    VkBlendFactor factorOf(GLenum f)
    {
        switch (f)
        {
        case GL_ZERO: return VK_BLEND_FACTOR_ZERO;
        case GL_ONE: return VK_BLEND_FACTOR_ONE;
        case GL_SRC_COLOR: return VK_BLEND_FACTOR_SRC_COLOR;
        case GL_ONE_MINUS_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case GL_DST_COLOR: return VK_BLEND_FACTOR_DST_COLOR;
        case GL_ONE_MINUS_DST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case GL_SRC_ALPHA: return VK_BLEND_FACTOR_SRC_ALPHA;
        case GL_ONE_MINUS_SRC_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case GL_DST_ALPHA: return VK_BLEND_FACTOR_DST_ALPHA;
        case GL_ONE_MINUS_DST_ALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case GL_CONSTANT_COLOR: return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case GL_SRC_ALPHA_SATURATE: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        default: return VK_BLEND_FACTOR_ONE;
        }
    }
    VkBlendOp opOf(GLenum e)
    {
        switch (e)
        {
        case GL_FUNC_SUBTRACT: return VK_BLEND_OP_SUBTRACT;
        case GL_FUNC_REVERSE_SUBTRACT: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case GL_MIN: return VK_BLEND_OP_MIN;
        case GL_MAX: return VK_BLEND_OP_MAX;
        default: return VK_BLEND_OP_ADD;
        }
    }
    VkCompareOp cmpOf(GLenum f)
    {
        switch (f)
        {
        case GL_NEVER: return VK_COMPARE_OP_NEVER;
        case GL_LESS: return VK_COMPARE_OP_LESS;
        case GL_EQUAL: return VK_COMPARE_OP_EQUAL;
        case GL_LEQUAL: return VK_COMPARE_OP_LESS_OR_EQUAL;
        case GL_GREATER: return VK_COMPARE_OP_GREATER;
        case GL_NOTEQUAL: return VK_COMPARE_OP_NOT_EQUAL;
        case GL_GEQUAL: return VK_COMPARE_OP_GREATER_OR_EQUAL;
        default: return VK_COMPARE_OP_ALWAYS;
        }
    }
    VkStencilOp sopOf(GLenum o)
    {
        switch (o)
        {
        case GL_ZERO: return VK_STENCIL_OP_ZERO;
        case GL_REPLACE: return VK_STENCIL_OP_REPLACE;
        case GL_INCR: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
        case GL_DECR: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
        case GL_INVERT: return VK_STENCIL_OP_INVERT;
        case GL_INCR_WRAP: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
        case GL_DECR_WRAP: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
        default: return VK_STENCIL_OP_KEEP;
        }
    }
    VkFormat attribFormat(const Attrib &a, bool integer)
    {
        if (a.type == GL_FLOAT)
        {
            static const VkFormat f[5] = {VK_FORMAT_UNDEFINED, VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT};
            return a.size >= 1 && a.size <= 4 ? f[a.size] : VK_FORMAT_UNDEFINED;
        }
        if (a.type == GL_UNSIGNED_BYTE && a.size == 4)
            return a.norm ? VK_FORMAT_R8G8B8A8_UNORM : integer ? VK_FORMAT_R8G8B8A8_UINT : VK_FORMAT_R8G8B8A8_USCALED;
        return VK_FORMAT_UNDEFINED;
    }
    struct PipeKey
    {
        uint32_t program;
        uint32_t colorFmt, depthFmt, viewMask;
        uint32_t topology, depthClamp;
        uint32_t blend, bsrc, bdst, bsrcA, bdstA, beq, beqA, cmask;
        uint32_t vfmt[8], vstride[8], vrate[8];
        uint32_t fdm;
    };
    VkPipeline pipeFor(const PipeKey &k, Program &p)
    {
        const uint64_t h = hashOf(&k, sizeof k);
        auto it = g.pipes.find(h);
        if (it != g.pipes.end())
            return it->second.p;
        const double t0 = nowS();
        VkPipelineShaderStageCreateInfo st[2]{};
        st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        st[0].module = p.vs;
        st[0].pName = "main";
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        st[1].module = p.fs;
        st[1].pName = "main";
        VkVertexInputBindingDescription bd[8];
        VkVertexInputAttributeDescription ad[8];
        uint32_t nb = 0;
        for (uint32_t i = 0; i < 8; ++i)
            if (k.vfmt[i])
            {
                bd[nb] = {i, k.vstride[i], k.vrate[i] ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
                ad[nb] = {i, i, static_cast<VkFormat>(k.vfmt[i]), 0};
                ++nb;
            }
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        vi.vertexBindingDescriptionCount = nb;
        vi.pVertexBindingDescriptions = bd;
        vi.vertexAttributeDescriptionCount = nb;
        vi.pVertexAttributeDescriptions = ad;
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = static_cast<VkPrimitiveTopology>(k.topology);
        VkPipelineViewportDepthClipControlCreateInfoEXT clip{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT};
        clip.negativeOneToOne = VK_TRUE; // GL's -1..1 depth
        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.pNext = &clip;
        vp.viewportCount = 1;
        vp.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.depthClampEnable = k.depthClamp ? VK_TRUE : VK_FALSE;
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        ds.minDepthBounds = 0.0f;
        ds.maxDepthBounds = 1.0f;
        VkPipelineColorBlendAttachmentState ba{};
        ba.blendEnable = k.blend ? VK_TRUE : VK_FALSE;
        ba.srcColorBlendFactor = factorOf(k.bsrc);
        ba.dstColorBlendFactor = factorOf(k.bdst);
        ba.colorBlendOp = opOf(k.beq);
        ba.srcAlphaBlendFactor = factorOf(k.bsrcA);
        ba.dstAlphaBlendFactor = factorOf(k.bdstA);
        ba.alphaBlendOp = opOf(k.beqA);
        ba.colorWriteMask = k.cmask;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = k.colorFmt ? 1u : 0u;
        cb.pAttachments = &ba;
        const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
                                      VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
                                      VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_CULL_MODE,
                                      VK_DYNAMIC_STATE_FRONT_FACE};
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = sizeof(dyn) / sizeof(dyn[0]);
        dy.pDynamicStates = dyn;
        const VkFormat cf = static_cast<VkFormat>(k.colorFmt);
        VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        ri.viewMask = k.viewMask;
        ri.colorAttachmentCount = k.colorFmt ? 1u : 0u;
        ri.pColorAttachmentFormats = &cf;
        ri.depthAttachmentFormat = static_cast<VkFormat>(k.depthFmt);
        ri.stencilAttachmentFormat = static_cast<VkFormat>(k.depthFmt);
        VkGraphicsPipelineCreateInfo pi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        pi.pNext = &ri;
        if (k.fdm)
            pi.flags |= VK_PIPELINE_CREATE_RENDERING_FRAGMENT_DENSITY_MAP_ATTACHMENT_BIT_EXT;
        pi.stageCount = 2;
        pi.pStages = st;
        pi.pVertexInputState = &vi;
        pi.pInputAssemblyState = &ia;
        pi.pViewportState = &vp;
        pi.pRasterizationState = &rs;
        pi.pMultisampleState = &ms;
        pi.pDepthStencilState = &ds;
        pi.pColorBlendState = &cb;
        pi.pDynamicState = &dy;
        pi.layout = g.layout;
        VkPipeline pipe = VK_NULL_HANDLE;
        const VkResult r = vkCreateGraphicsPipelines(g.dev, g.pipeCache, 1, &pi, nullptr, &pipe);
        if (r != VK_SUCCESS)
            std::fprintf(stderr, "[vk] pipeline for program %u didn't build (%d)\n", k.program, static_cast<int>(r));
        g.pipes[h].p = pipe;
        ++g_stats.pipesMade;
        g_stats.pipeMs += (nowS() - t0) * 1e3;
        return pipe;
    }

    // ---- the check: GL's pictures read back ----
    GLuint nameOf(const Tex *o)
    {
        for (auto &[n, t] : g_tex)
            if (&t == o)
                return n;
        return 0;
    }
    void glRead(const Tex *o, std::vector<uint8_t> &out)
    {
        const bool depth = isDepth(o->fmt), array = o->target == GL_TEXTURE_2D_ARRAY;
        const GLenum tgt = array ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D;
        out.resize(static_cast<size_t>(o->w) * o->h * o->layers * (depth ? 8u : 4u));
        ::glActiveTexture(GL_TEXTURE0 + 15);
        ::glBindTexture(tgt, nameOf(o));
        ::glPixelStorei(GL_PACK_ALIGNMENT, 1);
        if (depth)
            ::glGetTexImage(tgt, 0, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, out.data());
        else
            ::glGetTexImage(tgt, 0, GL_RGBA, GL_UNSIGNED_BYTE, out.data());
        ::glBindTexture(tgt, g_bound[15][array ? 1 : 0]);
        ::glActiveTexture(GL_TEXTURE0 + g_unit);
    }
    // A drawn-into image's contents from GL into its Vulkan copy (a checked pass starts from GL's pictures).
    void seed(GLuint name)
    {
        uint32_t layer = 0;
        Tex *o = imageOf(name, layer);
        if (!o || !o->rt || o->seededPass == g_passIndex)
            return;
        o->seededPass = g_passIndex;
        const bool depth = isDepth(o->fmt);
        std::vector<uint8_t> px;
        glRead(o, px);
        endRendering("a check seed");
        const size_t texels = static_cast<size_t>(o->w) * o->h * o->layers;
        VkBuffer sb = VK_NULL_HANDLE;
        VkDeviceSize off = 0;
        if (!depth)
        {
            uint8_t *p = stage(px.size(), sb, off);
            if (!p)
                return;
            std::memcpy(p, px.data(), px.size());
            VkBufferImageCopy c{};
            c.bufferOffset = off;
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, o->layers};
            c.imageExtent = {o->w, o->h, 1};
            vkCmdCopyBufferToImage(cmd(), sb, o->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        }
        else
        {
            uint8_t *p = stage(texels * 5u, sb, off);
            if (!p)
                return;
            for (size_t i = 0; i < texels; ++i)
            {
                std::memcpy(p + i * 4u, &px[i * 8u], 4);
                p[texels * 4u + i] = px[i * 8u + 4u];
            }
            VkBufferImageCopy c[2]{};
            c[0].bufferOffset = off;
            c[0].imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, o->layers};
            c[0].imageExtent = {o->w, o->h, 1};
            c[1] = c[0];
            c[1].bufferOffset = off + texels * 4u;
            c[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
            vkCmdCopyBufferToImage(cmd(), sb, o->image, VK_IMAGE_LAYOUT_GENERAL, 2, c);
        }
        barrier();
    }
    void dumpPpm(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h, bool amplifyDiff, const uint8_t *other)
    {
        FILE *f = std::fopen(path, "wb");
        if (!f)
            return;
        std::fprintf(f, "P6\n%u %u\n255\n", w, h);
        std::vector<uint8_t> line(static_cast<size_t>(w) * 3u);
        for (uint32_t y = 0; y < h; ++y)
        {
            const size_t row = static_cast<size_t>(h - 1u - y) * w * 4u; // GL rows from the bottom
            for (uint32_t x = 0; x < w; ++x)
                for (int c = 0; c < 3; ++c)
                {
                    const size_t i = row + x * 4u + c;
                    line[x * 3u + c] = amplifyDiff ? static_cast<uint8_t>(std::min(255, std::abs(int(rgba[i]) - int(other[i])) * 16)) : rgba[i];
                }
            std::fwrite(line.data(), 1, line.size(), f);
        }
        std::fclose(f);
    }
    // A pass: the draws into one framebuffer in a row (the check compares each against GL's).
    struct Scope
    {
        bool open = false;
        GLuint fbo = 0;
        uint32_t draws = 0, index = 0;
        const char *what = "";
        std::string last; // (the check: what the last draw read, for a pass that differs)
        GLuint depth = 0;  // and the depth it read, with its program's values (SOTC_VK_DUMP_DEPTH)
        std::vector<uint32_t> uA, uB;
    } g_scope;
    // After a checked pass: GL's picture against Vulkan's, layer by layer (both eyes of a multiview pass).
    void compareScope()
    {
        const Scope sc = g_scope;
        const Fbo &fb = g_fbo[sc.fbo];
        Tex *t = texOf(fb.color);
        uint32_t layer = 0;
        Tex *o = imageOf(fb.color, layer);
        if (!t || !o || isDepth(o->fmt))
            return;
        uint32_t first = 0, count = o->layers;
        if (fb.colorViews < 2 && t->view)
            first = layer, count = 1;
        std::vector<uint8_t> glpx;
        glRead(o, glpx);
        endRendering("a check compare");
        barrier();
        VkBuffer sb = VK_NULL_HANDLE;
        VkDeviceSize off = 0;
        uint8_t *p = stage(glpx.size(), sb, off);
        if (!p)
            return;
        VkBufferImageCopy c{};
        c.bufferOffset = off;
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, o->layers};
        c.imageExtent = {o->w, o->h, 1};
        vkCmdCopyImageToBuffer(cmd(), o->image, VK_IMAGE_LAYOUT_GENERAL, sb, 1, &c);
        submit(true);
        const uint8_t *vk = p;
        const size_t per = static_cast<size_t>(o->w) * o->h * 4u;
        std::string line;
        int worst = 0;
        for (uint32_t e = first; e < first + count; ++e)
        {
            uint64_t differ = 0, hist[6] = {};
            int maxd = 0;
            for (size_t i = e * per; i < (e + 1) * per; i += 4)
            {
                int d = 0;
                for (int k = 0; k < 4; ++k)
                    d = std::max(d, std::abs(int(glpx[i + k]) - int(vk[i + k])));
                if (d)
                {
                    ++differ;
                    hist[d == 1 ? 0 : d <= 3 ? 1 : d <= 7 ? 2 : d <= 15 ? 3 : d <= 63 ? 4 : 5]++;
                }
                maxd = std::max(maxd, d);
            }
            worst = std::max(worst, maxd);
            char b[256];
            std::snprintf(b, sizeof b, " layer%u differ %llu of %zu (max %d; 1 / 2-3 / 4-7 / 8-15 / 16-63 / 64+: %llu %llu %llu %llu %llu %llu)", e,
                          static_cast<unsigned long long>(differ), per / 4u, maxd, (unsigned long long)hist[0], (unsigned long long)hist[1], (unsigned long long)hist[2],
                          (unsigned long long)hist[3], (unsigned long long)hist[4], (unsigned long long)hist[5]);
            line += b;
        }
        ++g_stats.checks;
        std::fprintf(stderr, "[vk-check] %s frame %llu pass %u (%s, %u draws, %ux%u%s):%s\n", g_frameWhat, static_cast<unsigned long long>(g_stereoFrames), sc.index, sc.what,
                     sc.draws, o->w, o->h, fb.colorViews >= 2 ? " multiview" : "", line.c_str());
        if (worst > 1)
            std::fprintf(stderr, "[vk-check]   its last draw: %s\n", sc.last.c_str());
        static const bool dumpDepth = std::getenv("SOTC_VK_DUMP_DEPTH") != nullptr;
        static int depthDumps = 0;
        if (dumpDepth && worst > 1 && sc.depth && depthDumps < 4)
        {
            // the depth the pass read (GL's, as seeded), its uniforms and both pictures: to work out offline what GL computed
            uint32_t l = 0;
            if (Tex *dt = imageOf(sc.depth, l))
            {
                std::vector<uint8_t> dp;
                glRead(dt, dp);
                char path[512];
                std::snprintf(path, sizeof path, "%s/vkdepth-%d.bin", std::getenv("SOTC_VR_DUMP_DIR") ? std::getenv("SOTC_VR_DUMP_DIR") : ".", depthDumps);
                if (FILE *f = std::fopen(path, "wb"))
                {
                    uint32_t hdr[4] = {dt->w, dt->h, o->w, o->h};
                    std::fwrite(hdr, 4, 4, f);
                    float ua[4] = {}, ub[4] = {};
                    std::memcpy(ua, sc.uA.data(), std::min<size_t>(16, sc.uA.size() * 4));
                    std::memcpy(ub, sc.uB.data(), std::min<size_t>(16, sc.uB.size() * 4));
                    std::fwrite(ua, 4, 4, f);
                    std::fwrite(ub, 4, 4, f);
                    std::fwrite(dp.data(), 1, dp.size(), f);
                    std::fwrite(glpx.data() + first * per, 1, per, f);
                    std::fwrite(vk + first * per, 1, per, f);
                    std::fclose(f);
                }
                ++depthDumps;
            }
        }
        static const char *dir = std::getenv("SOTC_VR_DUMP_DIR");
        static const int maxDumps = std::getenv("SOTC_VK_DUMPS") ? std::atoi(std::getenv("SOTC_VK_DUMPS")) : 48;
        if (dir && worst > 1 && g_dumps < maxDumps)
        {
            g_dumps += 3;
            const uint8_t *gl0 = glpx.data() + first * per, *vk0 = vk + first * per;
            char path[512];
            std::snprintf(path, sizeof path, "%s/vk-%s-%06llu-p%02u-gl.ppm", dir, g_frameWhat, static_cast<unsigned long long>(g_stereoFrames), sc.index);
            dumpPpm(path, gl0, o->w, o->h, false, nullptr);
            std::snprintf(path, sizeof path, "%s/vk-%s-%06llu-p%02u-vk.ppm", dir, g_frameWhat, static_cast<unsigned long long>(g_stereoFrames), sc.index);
            dumpPpm(path, vk0, o->w, o->h, false, nullptr);
            std::snprintf(path, sizeof path, "%s/vk-%s-%06llu-p%02u-diff16.ppm", dir, g_frameWhat, static_cast<unsigned long long>(g_stereoFrames), sc.index);
            dumpPpm(path, gl0, o->w, o->h, true, vk0);
        }
    }
    void scopeEnd()
    {
        if (g_scope.open && g_checkFrame)
            compareScope();
        g_scope.open = false;
    }

    // ---- foveation: the density maps ----
    // Each eye's picture is a planar projection over its fov tangents, so along x at tangents (tx, ty) it holds
    // (1 + tx^2 + ty^2) / sqrt(1 + ty^2) times the pixels per radian its middle has (y likewise). A fragment that many
    // pixels wide (1, 2 or 4) never has less angular density than the middle. On top of that the density may fall
    // below the middle's away from the full region's centre: full within `inner` degrees, then linearly down to
    // 1 / gmax over `ramp` degrees. Turnip reads the map on the CPU when it records each pass that has it, one value per
    // bin at the bin's middle, so each texel holds the finest value within half a bin of it (SOTC_VR_FOVEATION_REACH,
    // target pixels), and a texel turns coarser only once the full region plus SOTC_VR_FOVEATION_HYST degrees no
    // longer reaches it (a gaze resting near a bin's edge doesn't flip the bin from frame to frame).
    // Rows: framebuffer row 0 is the picture's bottom (tan down), as GL's.
    uint32_t fovMinDraws()
    {
        static const uint32_t v = std::getenv("SOTC_VR_FOVEATION_MIN_DRAWS") ? static_cast<uint32_t>(std::atoi(std::getenv("SOTC_VR_FOVEATION_MIN_DRAWS"))) : 16u;
        return v;
    }
    bool fovMakeMap(FovMap &m, uint32_t w, uint32_t h)
    {
        m.fbW = w, m.fbH = h;
        m.mw = (w + 31u) / 32u, m.mh = (h + 31u) / 32u;
        const uint32_t layers = g_fov.layers >= 2 ? 2u : 1u;
        for (FovMap::Img &im : m.img)
        {
            VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ci.imageType = VK_IMAGE_TYPE_2D;
            ci.format = VK_FORMAT_R8G8_UNORM;
            ci.extent = {m.mw, m.mh, 1};
            ci.mipLevels = 1;
            ci.arrayLayers = layers;
            ci.samples = VK_SAMPLE_COUNT_1_BIT;
            ci.tiling = VK_IMAGE_TILING_LINEAR;
            ci.usage = VK_IMAGE_USAGE_FRAGMENT_DENSITY_MAP_BIT_EXT;
            ci.initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;
            if (vkCreateImage(g.dev, &ci, nullptr, &im.image) != VK_SUCCESS)
                return false;
            VkMemoryRequirements req{};
            vkGetImageMemoryRequirements(g.dev, im.image, &req);
            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            ai.allocationSize = req.size;
            ai.memoryTypeIndex = memType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            if (vkAllocateMemory(g.dev, &ai, nullptr, &im.mem) != VK_SUCCESS)
                return false;
            vkBindImageMemory(g.dev, im.image, im.mem, 0);
            void *p = nullptr;
            if (vkMapMemory(g.dev, im.mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p)
                return false;
            VkImageSubresource sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
            VkSubresourceLayout lay{};
            vkGetImageSubresourceLayout(g.dev, im.image, &sub, &lay);
            im.data = static_cast<uint8_t *>(p) + lay.offset;
            im.pitch = lay.rowPitch;
            im.layerPitch = lay.arrayPitch;
            for (uint32_t l = 0; l < layers; ++l)
                for (uint32_t j = 0; j < m.mh; ++j)
                    std::memset(im.data + l * im.layerPitch + j * im.pitch, 255, 2u * m.mw); // full density until built
            im.view = makeView(im.image, VK_FORMAT_R8G8_UNORM, layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D, 0, 1, 0, layers, VK_IMAGE_ASPECT_COLOR_BIT);
            if (!im.view)
                return false;
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_FRAGMENT_DENSITY_MAP_READ_BIT_EXT;
            b.oldLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;
            b.newLayout = VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = im.image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
            vkCmdPipelineBarrier(preCmd(), VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_FRAGMENT_DENSITY_PROCESS_BIT_EXT, 0, 0, nullptr, 0, nullptr, 1, &b);
        }
        std::fprintf(stderr, "[vk-fov] maps %ux%u (%u layer%s, 32-pixel texels) for the %ux%u world passes, two images each\n", m.mw, m.mh, layers, layers > 1 ? "s" : "", w, h);
        m.made = true;
        return true;
    }
    double angleDeg(double ax, double ay, double bx, double by)
    {
        const double na = std::sqrt(1 + ax * ax + ay * ay), nb = std::sqrt(1 + bx * bx + by * by);
        return std::acos(std::clamp((ax * bx + ay * by + 1) / (na * nb), -1.0, 1.0)) * 57.29577951308232;
    }
    // The fragment sizes the shape asks for, per eye: frag[(e * N + k) * 2 + axis]; true if they changed.
    bool fovBuild(FovMap &m, const Foveation &f, std::vector<uint8_t> &frag, double shaded[2])
    {
        static const double hyst = std::getenv("SOTC_VR_FOVEATION_HYST") ? std::clamp(std::atof(std::getenv("SOTC_VR_FOVEATION_HYST")), 0.0, 30.0) : 3.0;
        static double rx = -1, ry = -1;
        if (rx < 0)
        {
            const char *v = std::getenv("SOTC_VR_FOVEATION_REACH");
            rx = ry = 192.0; // half the 384 x 384 bins Turnip picks for the foveated world passes at 1024 and 1440 (traces)
            if (v && *v && std::sscanf(v, "%lf,%lf", &rx, &ry) < 2)
                ry = rx;
        }
        const uint32_t W = m.mw, H = m.mh, N = W * H;
        const double gmax = std::max(1.0f, f.gmax), ramp = std::max(0.01f, f.ramp);
        const auto size = [](double c) -> uint8_t { return c >= 4.0 ? 4 : c >= 2.0 ? 2 : 1; };
        frag.assign(4u * N, 1);
        const bool prev = m.frag.size() == frag.size();
        const int wx = static_cast<int>(rx / 32.0 + 0.5), wy = static_cast<int>(ry / 32.0 + 0.5);
        std::vector<uint8_t> want(4u * N), tmp(N);
        for (int e = 0; e < 2; ++e)
        {
            if (!(f.eyes & (1 << e)))
            {
                std::fill(frag.begin() + 2u * e * N, frag.begin() + 2u * (e + 1) * N, 1);
                shaded[e] = 100.0;
                continue;
            }
            const double tl = f.tan[e][0], tr = f.tan[e][1], tu = f.tan[e][2], td = f.tan[e][3];
            for (uint32_t j = 0; j < H; ++j)
            {
                const double Y = std::min((j + 0.5) * 32.0, static_cast<double>(m.fbH));
                const double ty = td + (tu - td) * Y / m.fbH;
                for (uint32_t i = 0; i < W; ++i)
                {
                    const double X = std::min((i + 0.5) * 32.0, static_cast<double>(m.fbW));
                    const double tx = tl + (tr - tl) * X / m.fbW;
                    const double q = 1.0 + tx * tx + ty * ty;
                    const double deg = angleDeg(tx, ty, f.c[e][0], f.c[e][1]);
                    const double gs = 1.0 + (gmax - 1.0) * std::clamp((deg - f.inner) / ramp, 0.0, 1.0);
                    const double gl = 1.0 + (gmax - 1.0) * std::clamp((deg - f.inner - hyst) / ramp, 0.0, 1.0);
                    const double ax = q / std::sqrt(1.0 + ty * ty), ay = q / std::sqrt(1.0 + tx * tx);
                    const uint32_t k = j * W + i;
                    want[k] = size(gs * ax);
                    want[N + k] = size(gs * ay);
                    want[2 * N + k] = size(gl * ax);
                    want[3 * N + k] = size(gl * ay);
                }
            }
            // the finest within the reach: a separable minimum
            for (int c = 0; c < 4; ++c)
            {
                uint8_t *pl = want.data() + c * N;
                for (uint32_t j = 0; j < H; ++j)
                    for (int i = 0; i < static_cast<int>(W); ++i)
                    {
                        uint8_t v = 4;
                        for (int ii = std::max(0, i - wx); ii <= std::min(static_cast<int>(W) - 1, i + wx) && v > 1; ++ii)
                            v = std::min(v, pl[j * W + ii]);
                        tmp[j * W + i] = v;
                    }
                for (int j = 0; j < static_cast<int>(H); ++j)
                    for (uint32_t i = 0; i < W; ++i)
                    {
                        uint8_t v = 4;
                        for (int jj = std::max(0, j - wy); jj <= std::min(static_cast<int>(H) - 1, j + wy) && v > 1; ++jj)
                            v = std::min(v, tmp[jj * W + i]);
                        pl[j * W + i] = v;
                    }
            }
            double area = 0, sh = 0;
            for (uint32_t k = 0; k < N; ++k)
            {
                for (int a = 0; a < 2; ++a)
                {
                    const uint8_t strict = want[a * N + k], loose = want[(2 + a) * N + k];
                    uint8_t v = strict;
                    if (prev)
                    {
                        const uint8_t was = m.frag[(e * N + k) * 2 + a];
                        v = strict < was ? strict : loose > was ? loose : was;
                    }
                    frag[(e * N + k) * 2 + a] = v;
                }
                const uint32_t i = k % W, j = k / W;
                const double ox = std::min(32.0, m.fbW - i * 32.0), oy = std::min(32.0, m.fbH - j * 32.0);
                area += ox * oy;
                sh += ox * oy / (frag[(e * N + k) * 2] * frag[(e * N + k) * 2 + 1]);
            }
            shaded[e] = area > 0 ? 100.0 * sh / area : 100.0;
        }
        return !prev || frag != m.frag;
    }
    VkImageView fovMapView(uint32_t w, uint32_t h)
    {
        FovMap &m = g_fov.map;
        if (m.failed)
            return VK_NULL_HANDLE;
        if (m.made && (m.fbW != w || m.fbH != h))
        {
            ++g_fov.full;
            return VK_NULL_HANDLE; // (one eye size per run)
        }
        if (!m.made && !fovMakeMap(m, w, h))
        {
            std::fprintf(stderr, "[vk-fov] the density maps weren't made: foveation off\n");
            m.failed = true;
            return VK_NULL_HANDLE;
        }
        const Foveation &f = g_fov.want;
        const auto same = [](const Foveation &a, const Foveation &b)
        {
            return a.level == b.level && a.eyes == b.eyes && a.inner == b.inner && a.ramp == b.ramp && a.gmax == b.gmax && std::memcmp(a.c, b.c, sizeof a.c) == 0 &&
                   std::memcmp(a.tan, b.tan, sizeof a.tan) == 0;
        };
        if (!m.built || !same(m.was, f))
        {
            // No rendering is open here (beginRendering ended the last), and Turnip reads a map when it ends a pass
            // that has it: a changed map still goes into the other image.
            const double t0 = nowS();
            std::vector<uint8_t> frag;
            double shaded[2];
            const bool changed = fovBuild(m, f, frag, shaded);
            m.was = f;
            m.built = true;
            ++g_fov.builds;
            if (changed)
            {
                const int next = m.cur ^ 1;
                FovMap::Img &im = m.img[next];
                const uint32_t N = m.mw * m.mh;
                const auto value = [](uint8_t s) { return static_cast<uint8_t>(s == 4 ? 63 : s == 2 ? 127 : 255); }; // Turnip: 1 / density, floored
                const bool layered = g_fov.layers >= 2;
                uint32_t count[2][3][3] = {};
                for (uint32_t l = 0; l < (layered ? 2u : 1u); ++l)
                    for (uint32_t j = 0; j < m.mh; ++j)
                        for (uint32_t i = 0; i < m.mw; ++i)
                        {
                            const uint32_t k = j * m.mw + i;
                            uint8_t sx = frag[(l * N + k) * 2], sy = frag[(l * N + k) * 2 + 1];
                            if (!layered)
                                sx = std::min(sx, frag[(N + k) * 2]), sy = std::min(sy, frag[(N + k) * 2 + 1]); // one map for both eyes: the finer
                            uint8_t *px = im.data + l * im.layerPitch + j * im.pitch + 2u * i;
                            px[0] = value(sx);
                            px[1] = value(sy);
                            count[l][sx == 4 ? 2 : sx - 1][sy == 4 ? 2 : sy - 1]++;
                        }
                m.cur = next;
                if (m.frag.size() == frag.size())
                {
                    // flicker: a texel that goes back the other way within 0.2 s of its last change (quicker than a gaze moves the region past a bin)
                    const double tnow = nowS();
                    if (m.dir.size() != frag.size())
                        m.dir.assign(frag.size(), 0), m.dirAt.assign(frag.size(), -10.0);
                    for (size_t k = 0; k < frag.size(); ++k)
                        if (frag[k] != m.frag[k])
                        {
                            const int8_t d = frag[k] < m.frag[k] ? 1 : -1;
                            (d > 0 ? g_fov.finer : g_fov.coarser)++;
                            if (m.dir[k] == -d && tnow - m.dirAt[k] < 0.2)
                                ++g_fov.flips;
                            m.dir[k] = d;
                            m.dirAt[k] = tnow;
                        }
                }
                m.frag.swap(frag);
                m.shaded[0] = shaded[0], m.shaded[1] = shaded[1];
                ++g_fov.changed;
                const double now = nowS();
                if (g_fov.logged < 16 || now - g_fov.logAt > 10.0)
                {
                    ++g_fov.logged;
                    g_fov.logAt = now;
                    static const char *states[4] = {"fixed", "gaze", "held", "easing"};
                    for (int e = 0; e < 2; ++e)
                    {
                        const uint32_t(&c)[3][3] = count[layered ? e : 0];
                        std::fprintf(stderr, "[vk-fov] %s eye map, level %d, %s: centre %.1f, %.1f degrees, full within %.1f, 1/%.1f past %.1f; texels 1x1 %u, 2x1 %u, 1x2 %u, "
                                             "2x2 %u, 4x2 %u, 2x4 %u, 4x4 %u; fragments %.1f%% of the pixels\n",
                                     e ? "right" : "left", f.level, states[f.state & 3], std::atan(f.c[e][0]) * 57.29578, std::atan(f.c[e][1]) * 57.29578, f.inner, f.gmax,
                                     f.inner + f.ramp, c[0][0], c[1][0], c[0][1], c[1][1], c[2][1], c[1][2], c[2][2], shaded[e]);
                    }
                }
            }
            const double ms = (nowS() - t0) * 1e3;
            g_fov.buildMs += ms;
            g_fov.buildMax = std::max(g_fov.buildMax, ms);
        }
        g_fov.shadedSum += 0.5 * (m.shaded[0] + m.shaded[1]);
        ++g_fov.shadedN;
        return m.img[m.cur].view;
    }

    // ---- recording ----
    VkImageView attachOf(GLuint name, int views, uint32_t &w, uint32_t &h, VkFormat &fmt)
    {
        uint32_t layer = 0;
        Tex *t = texOf(name);
        Tex *o = imageOf(name, layer);
        if (!t || !o)
            return VK_NULL_HANDLE;
        w = o->w, h = o->h, fmt = o->fmt;
        const VkImageAspectFlags aspect = isDepth(o->fmt) ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) : VK_IMAGE_ASPECT_COLOR_BIT;
        if (views >= 2)
        {
            if (!o->mvView)
                o->mvView = makeView(o->image, o->fmt, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 0, 1, 0, 2, aspect);
            return o->mvView;
        }
        if (t->view)
        {
            if (!t->attachView)
                t->attachView = makeView(o->image, o->fmt, VK_IMAGE_VIEW_TYPE_2D, 0, 1, layer, 1, aspect);
            return t->attachView;
        }
        if (!o->attachView)
            o->attachView = makeView(o->image, o->fmt, VK_IMAGE_VIEW_TYPE_2D, 0, 1, 0, 1, aspect);
        return o->attachView;
    }
    // A clear that opens a rendering: done by its load ops (no load of what's there, no clear pass after it).
    struct BeginClear
    {
        bool color = false, depth = false, stencil = false, used = false;
        VkClearValue c{}, ds{};
    } g_beginClear;
    bool beginRendering(uint32_t &viewMask, VkFormat &cf, VkFormat &df)
    {
        const Fbo &fb = g_fbo[g_curFbo];
        viewMask = fb.colorViews >= 2 ? 3u : 0u;
        uint32_t w = 0, h = 0, w2 = 0, h2 = 0;
        cf = df = VK_FORMAT_UNDEFINED;
        if (g_checkFrame)
        {
            // the pass starts from GL's pictures
            for (GLuint n : {fb.color, fb.depth})
                if (n)
                    seed(n);
        }
        if (g_rec.rendering && g_rec.fbo == g_curFbo)
        {
            const Fbo &cur = g_fbo[g_rec.fbo];
            uint32_t a, b;
            if (cur.color)
                attachOf(cur.color, cur.colorViews, a, b, cf);
            if (cur.depth)
                attachOf(cur.depth, cur.depthViews, a, b, df);
            return true;
        }
        endRendering();
        const VkImageView cv = fb.color ? attachOf(fb.color, fb.colorViews, w, h, cf) : VK_NULL_HANDLE;
        const VkImageView dv = fb.depth ? attachOf(fb.depth, fb.depthViews, w2, h2, df) : VK_NULL_HANDLE;
        if (!cv && !dv)
            return false;
        if (!cv)
            w = w2, h = h2;
        // held clears of what this rendering draws into: its load ops (multiview: both layers alike)
        if (!g_held.empty())
        {
            auto take = [&](GLuint name, int views, bool depth, VkClearValue &v) -> bool
            {
                uint32_t layer = 0;
                Tex *t = texOf(name);
                Tex *o = name ? imageOf(name, layer) : nullptr;
                if (!o)
                    return false;
                const bool both = views >= 2 && o->layers == 2;
                if (!both && !(t && t->view))
                    return false;
                int at[2] = {-1, -1};
                for (size_t i = 0; i < g_held.size(); ++i)
                    if (g_held[i].o == o && g_held[i].depth == depth && g_held[i].layer < 2u)
                        at[g_held[i].layer] = static_cast<int>(i);
                const int first = both ? 0 : static_cast<int>(layer);
                if (at[first] < 0 || (both && (at[1] < 0 || std::memcmp(&g_held[at[0]].v, &g_held[at[1]].v, sizeof(VkClearValue)) != 0)))
                    return false;
                v = g_held[at[first]].v;
                const int a = both ? std::max(at[0], at[1]) : at[first], b = both ? std::min(at[0], at[1]) : -1;
                g_held.erase(g_held.begin() + a);
                if (b >= 0)
                    g_held.erase(g_held.begin() + b);
                return true;
            };
            VkClearValue v{};
            if (cv && !g_beginClear.color && take(fb.color, fb.colorViews, false, v))
                g_beginClear.color = true, g_beginClear.c = v, ++g_heldFolded;
            if (dv && !g_beginClear.depth && take(fb.depth, fb.depthViews, true, v))
                g_beginClear.depth = g_beginClear.stencil = true, g_beginClear.ds = v, ++g_heldFolded;
            flushClears(); // (the rest)
        }
        barrier();
        const uint32_t ord = g_rendOrd++;
        // Foveation: the draw-heavy multiview world passes at the eye size, with depth (their draw count the frame before).
        // A map forces a pass tiled: every one of these goes on from pictures cleared or drawn before it, so tiled it
        // loads and stores both layers of both attachments, where untiled (Turnip's choice for most of them) it draws
        // straight into them. Measured in docs/VR_ARCHITECTURE.md (round 5): only the first world pass gained.
        VkImageView fdmView = VK_NULL_HANDLE;
        if (g_fov.available && g_fov.want.level > 0 && g_inPass && std::strcmp(g_frameWhat, "stereo") == 0 && viewMask == 3u && cv && dv &&
            w == g_fov.want.width && h == g_fov.want.height && ord < 256u && g_lastDraws[ord] >= fovMinDraws())
        {
            // SOTC_VK_FOV_PASSES (a mask, bit n the n-th such pass of the stereo frame; all by default): the map only
            // on the passes where it pays. Bit 0 is the background (the sky and far scenery, reduced to 256 x 256
            // after), bit 1 the picture.
            static const uint32_t mask = std::getenv("SOTC_VK_FOV_PASSES") ? static_cast<uint32_t>(std::strtoul(std::getenv("SOTC_VK_FOV_PASSES"), nullptr, 0)) : ~0u;
            const uint32_t n = g_fovCand++;
            if (n < 32u && ((mask >> n) & 1u))
                fdmView = fovMapView(w, h);
        }
        {
            Slot &s = slot();
            if (s.passQ && s.passQUsed + 2u <= 512u)
            {
                PassRec r{ord, w, h, 0, s.passQUsed, static_cast<uint8_t>(viewMask ? 1 : 0), static_cast<uint8_t>(dv ? 1 : 0), static_cast<uint8_t>(fdmView ? 1 : 0),
                          static_cast<uint8_t>(std::strcmp(g_frameWhat, "stereo") == 0 ? 1 : 0), 0u};
                vkCmdWriteTimestamp(s.cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s.passQ, r.q);
                s.passQUsed += 2u;
                s.passRecs.push_back(r);
                g_rec.passRec = static_cast<int>(s.passRecs.size()) - 1;
            }
        }
        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = cv;
        ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        da = ca;
        da.imageView = dv;
        VkRenderingAttachmentInfo sa = da;
        if (g_beginClear.color)
            ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, ca.clearValue = g_beginClear.c;
        if (g_beginClear.depth)
            da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, da.clearValue = g_beginClear.ds;
        if (g_beginClear.stencil)
            sa.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, sa.clearValue = g_beginClear.ds;
        g_beginClear.used = true;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {w, h}};
        ri.layerCount = viewMask ? 1u : 1u;
        ri.viewMask = viewMask;
        ri.colorAttachmentCount = cv ? 1u : 0u;
        ri.pColorAttachments = &ca;
        ri.pDepthAttachment = dv ? &da : nullptr;
        ri.pStencilAttachment = dv ? &sa : nullptr;
        VkRenderingFragmentDensityMapAttachmentInfoEXT fi{VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_DENSITY_MAP_ATTACHMENT_INFO_EXT};
        if (fdmView)
        {
            fi.imageView = fdmView;
            fi.imageLayout = VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT;
            ri.pNext = &fi;
            ++g_fov.passes;
        }
        vkCmdBeginRendering(cmd(), &ri);
        if (g_plog)
        {
            char b[256];
            std::snprintf(b, sizeof b, "#%u %ux%u%s colour %s (%s) depth %s (%s%s)", ord, w, h, viewMask ? " mv" : "", fb.color ? plogName(fb.color).c_str() : "-",
                          !cv ? "-" : ca.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? "clear" : "load", fb.depth ? plogName(fb.depth).c_str() : "-",
                          !dv ? "-" : da.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? "clear" : "load", dv && sa.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? "+s" : "");
            g_plogLine = g_plogBetween + (g_plogBetween.empty() ? "" : " ") + b + ":";
            g_plogBetween.clear();
            g_plogLabel = ~0u;
            g_plogReads.clear();
        }
        const int keepRec = g_rec.passRec;
        g_rec.rendering = true;
        g_rec.fdm = fdmView != VK_NULL_HANDLE;
        g_rec.ord = ord;
        g_rec.draws = 0;
        g_rec.passRec = keepRec;
        g_rec.fbo = g_curFbo;
        g_rec.extentW = w, g_rec.extentH = h;
        {
            uint32_t l = 0;
            for (GLuint n : {fb.color, fb.depth})
                if (Tex *o = n ? imageOf(n, l) : nullptr)
                    o->useSerial = slot().serial;
        }
        {
            const Tex *ct = fb.color ? texOf(fb.color) : nullptr;
            g_rec.flipY = ct && ct->flipY;
        }
        g_rec.pipe = VK_NULL_HANDLE;
        g_rec.dyn = 0;
        g_rec.ib = VK_NULL_HANDLE;
        std::fill(std::begin(g_rec.vb), std::end(g_rec.vb), VK_NULL_HANDLE);
        g_rec.pcValid = false;
        g_rec.setsBound = false;
        return true;
    }
    void scopeFor(GLuint fbo);
    // A clear that covers all of a single-layer framebuffer over one layer of a two-layer image (colour, depth and
    // stencil as far as it has them): held back for the multiview rendering of both layers that usually follows.
    bool holdClear(GLbitfield mask, bool fullColour)
    {
        if (!foldOn() || !g_inFrame || g_checkFrame)
            return false;
        const Fbo &fb = g_fbo[g_curFbo];
        if (fb.colorViews >= 2 || fb.depthViews >= 2 || (!fb.color && !fb.depth))
            return false;
        Tex *ct = fb.color ? texOf(fb.color) : nullptr, *dt = fb.depth ? texOf(fb.depth) : nullptr;
        uint32_t cl = 0, dl = 0;
        Tex *co = fb.color ? imageOf(fb.color, cl) : nullptr, *dO = fb.depth ? imageOf(fb.depth, dl) : nullptr;
        if ((fb.color && (!ct || !ct->view || !co || co->layers != 2 || !(mask & GL_COLOR_BUFFER_BIT) || !fullColour)) ||
            (fb.depth && (!dt || !dt->view || !dO || dO->layers != 2 || !(mask & GL_DEPTH_BUFFER_BIT) || !g_st.depthMask || !(mask & GL_STENCIL_BUFFER_BIT) ||
                          (g_st.swrite[0] & 0xFFu) != 0xFFu)) ||
            (!fb.color && (mask & GL_COLOR_BUFFER_BIT)) || (!fb.depth && (mask & (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT))))
            return false;
        endRendering();
        // (a held clear of the same layer before it is simply replaced)
        auto put = [&](Tex *o, uint32_t layer, bool depth, const VkClearValue &v)
        {
            for (HeldClear &h : g_held)
                if (h.o == o && h.layer == layer && h.depth == depth)
                {
                    h.v = v;
                    return;
                }
            g_held.push_back({o, layer, depth, v});
        };
        if (co)
        {
            VkClearValue v{};
            std::memcpy(v.color.float32, g_st.clearColor, sizeof(float) * 4);
            put(co, cl, false, v);
        }
        if (dO)
        {
            VkClearValue v{};
            v.depthStencil = {static_cast<float>(g_st.clearDepth), static_cast<uint32_t>(g_st.clearStencil)};
            put(dO, dl, true, v);
        }
        plogNote(fb.color ? fb.color : fb.depth, "held");
        return true;
    }
    void clearNow(GLbitfield mask)
    {
        scopeFor(g_curFbo);
        uint32_t vm = 0;
        VkFormat cf, df;
        if (!(g_rec.rendering && g_rec.fbo == g_curFbo))
        {
            // opening the rendering: the clear as its load ops
            const bool cm = g_st.cmask[0] && g_st.cmask[1] && g_st.cmask[2] && g_st.cmask[3];
            if (holdClear(mask, cm))
                return;
            g_beginClear = BeginClear{};
            g_beginClear.color = (mask & GL_COLOR_BUFFER_BIT) && cm;
            g_beginClear.depth = (mask & GL_DEPTH_BUFFER_BIT) && g_st.depthMask;
            g_beginClear.stencil = (mask & GL_STENCIL_BUFFER_BIT) && (g_st.swrite[0] & 0xFFu) == 0xFFu;
            std::memcpy(g_beginClear.c.color.float32, g_st.clearColor, sizeof(float) * 4);
            g_beginClear.ds.depthStencil = {static_cast<float>(g_st.clearDepth), static_cast<uint32_t>(g_st.clearStencil)};
            const bool ok = beginRendering(vm, cf, df);
            const bool used = g_beginClear.used;
            const BeginClear done = g_beginClear;
            g_beginClear = BeginClear{};
            if (!ok)
                return;
            if (used)
            {
                // what the load ops couldn't do (a masked colour, a stencil under a write mask) as before
                mask &= ~((done.color ? GL_COLOR_BUFFER_BIT : 0u) | (done.depth ? GL_DEPTH_BUFFER_BIT : 0u) | (done.stencil ? GL_STENCIL_BUFFER_BIT : 0u));
                if (!mask)
                    return;
            }
        }
        else if (!beginRendering(vm, cf, df))
            return;
        VkClearAttachment c[2]{};
        uint32_t n = 0;
        if ((mask & GL_COLOR_BUFFER_BIT) && cf != VK_FORMAT_UNDEFINED)
        {
            if (!(g_st.cmask[0] && g_st.cmask[1] && g_st.cmask[2] && g_st.cmask[3]))
                skip("a colour clear with a colour mask");
            c[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            c[n].colorAttachment = 0;
            std::memcpy(c[n].clearValue.color.float32, g_st.clearColor, sizeof(float) * 4);
            ++n;
        }
        VkImageAspectFlags ds = 0;
        if ((mask & GL_DEPTH_BUFFER_BIT) && df != VK_FORMAT_UNDEFINED && g_st.depthMask)
            ds |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if ((mask & GL_STENCIL_BUFFER_BIT) && df != VK_FORMAT_UNDEFINED)
            ds |= VK_IMAGE_ASPECT_STENCIL_BIT;
        if (ds)
        {
            c[n].aspectMask = ds;
            c[n].clearValue.depthStencil = {static_cast<float>(g_st.clearDepth), static_cast<uint32_t>(g_st.clearStencil)};
            ++n;
        }
        if (!n)
            return;
        VkClearRect r{};
        r.rect = {{0, 0}, {g_rec.extentW, g_rec.extentH}};
        r.baseArrayLayer = 0;
        r.layerCount = 1;
        vkCmdClearAttachments(cmd(), n, c, 1, &r);
    }

    void drawNow(GLenum mode, bool indexed, uint32_t count, uint32_t first, uint32_t instances, uint32_t baseInstance)
    {
        if (mode != GL_TRIANGLES && mode != GL_TRIANGLE_STRIP)
        {
            skip("not triangles");
            return;
        }
        scopeFor(g_curFbo);
        Program *p = curProgram();
        if (!p || !build(g_curProgram, *p))
        {
            skip("no program");
            return;
        }
        // the textures the program reads (resolved before the rendering starts: a check seeds them)
        uint32_t pc[8] = {};
        for (size_t k = 0; k < p->samplers.size() && k < 8; ++k)
        {
            const Samp &s = p->samplers[k];
            auto it = p->vals.find(s.name);
            const int unit = it != p->vals.end() && !it->second.empty() ? static_cast<int>(it->second[0]) : 0;
            const int tgt = s.kind == 1 ? 1 : s.kind == 2 ? 2 : 0;
            const GLuint name = unit >= 0 && unit < 16 ? g_bound[unit][tgt] : 0;
            uint32_t slotIndex = name ? slotFor(name, s.kind) : ~0u;
            if (slotIndex != ~0u && s.kind != 2)
                if (Tex *bt = texOf(name))
                    if (Tex *o = bt->fastOwner)
                        o->useSerial = slot().serial;
            if (slotIndex != ~0u && g_checkFrame)
                seed(name); // (only what's drawn into)
            pc[k] = slotIndex == ~0u ? 0u : slotIndex; // (unbound: slot 0, as GL reads an incomplete texture: nothing the picture keeps)
        }
        if (g_checkFrame)
        {
            // what this draw reads, for the check's line when its pass differs
            char b[160];
            auto mode = p->vals.find("uMode");
            std::snprintf(b, sizeof b, "program %u mode %d", g_curProgram, mode != p->vals.end() && !mode->second.empty() ? static_cast<int>(mode->second[0]) : -1);
            std::string d = b;
            for (size_t k = 0; k < p->samplers.size() && k < 8; ++k)
            {
                auto it = p->vals.find(p->samplers[k].name);
                const int unit = it != p->vals.end() && !it->second.empty() ? static_cast<int>(it->second[0]) : 0;
                const int tgt = p->samplers[k].kind == 1 ? 1 : p->samplers[k].kind == 2 ? 2 : 0;
                const GLuint name = unit >= 0 && unit < 16 ? g_bound[unit][tgt] : 0;
                const Tex *t = texOf(name);
                uint32_t l = 0;
                const Tex *o = name ? imageOf(name, l) : nullptr;
                std::snprintf(b, sizeof b, "; %s unit %d tex %u %ux%u levels %u min 0x%x mag 0x%x wrap 0x%x/0x%x%s", p->samplers[k].name.c_str(), unit, name,
                              o ? o->w : 0, o ? o->h : 0, o ? o->vkLevels : 0, t ? t->minF : 0, t ? t->magF : 0, t ? t->wrapS : 0, t ? t->wrapT : 0,
                              t && t->view ? " (a view)" : "");
                d += b;
            }
            g_scope.last = d;
            g_scope.depth = 0;
            for (size_t k = 0; k < p->samplers.size(); ++k)
                if (p->samplers[k].name == "uDepth")
                {
                    auto it = p->vals.find("uDepth");
                    const int unit = it != p->vals.end() && !it->second.empty() ? static_cast<int>(it->second[0]) : 0;
                    g_scope.depth = unit >= 0 && unit < 16 ? g_bound[unit][0] : 0;
                }
            g_scope.uA = p->vals["uA"];
            g_scope.uB = p->vals["uB"];
        }
        uint32_t viewMask = 0;
        VkFormat cf, df;
        const bool began = beginRendering(viewMask, cf, df);
        g_beginClear = BeginClear{}; // (held clears it took are done)
        if (!began)
        {
            skip("no target");
            return;
        }
        if (g_plog)
        {
            auto mode = p->vals.find("uMode");
            const uint32_t label = p->id * 100u + (mode != p->vals.end() && !mode->second.empty() ? mode->second[0] % 100u : 99u);
            if (label != g_plogLabel)
            {
                g_plogLine += " p" + std::to_string(label / 100u) + "/" + std::to_string(label % 100u);
                g_plogLabel = label;
            }
            for (size_t k = 0; k < p->samplers.size() && k < 8; ++k)
            {
                auto it = p->vals.find(p->samplers[k].name);
                const int unit = it != p->vals.end() && !it->second.empty() ? static_cast<int>(it->second[0]) : 0;
                const int tgt = p->samplers[k].kind == 1 ? 1 : p->samplers[k].kind == 2 ? 2 : 0;
                const GLuint name = unit >= 0 && unit < 16 ? g_bound[unit][tgt] : 0;
                const Tex *t = texOf(name);
                if (!name || !t || p->samplers[k].kind == 2 || std::find(g_plogReads.begin(), g_plogReads.end(), name) != g_plogReads.end())
                    continue;
                uint32_t l = 0;
                const Tex *o = imageOf(name, l);
                if (!o || !o->rt)
                    continue; // (only the pictures drawn into are of interest)
                g_plogReads.push_back(name);
                g_plogLine += " <" + p->samplers[k].name + " " + plogName(name) + (p->samplers[k].kind == 3 ? " stencil" : "") + ">";
            }
        }
        VkCommandBuffer c = cmd();
        // vertex input
        PipeKey k{};
        k.program = p->id;
        k.colorFmt = static_cast<uint32_t>(cf);
        k.depthFmt = static_cast<uint32_t>(df);
        k.viewMask = viewMask;
        k.fdm = g_rec.fdm ? 1u : 0u;
        k.topology = mode == GL_TRIANGLES ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        k.depthClamp = g_st.depthClamp ? 1u : 0u;
        k.blend = g_st.blend ? 1u : 0u;
        if (g_st.blend)
            k.bsrc = g_st.bsrc, k.bdst = g_st.bdst, k.bsrcA = g_st.bsrcA, k.bdstA = g_st.bdstA, k.beq = g_st.beq, k.beqA = g_st.beqA;
        k.cmask = (g_st.cmask[0] ? 1u : 0u) | (g_st.cmask[1] ? 2u : 0u) | (g_st.cmask[2] ? 4u : 0u) | (g_st.cmask[3] ? 8u : 0u);
        const Vao &vao = g_vao[g_curVao];
        VkBuffer vb[8] = {};
        VkDeviceSize vo[8] = {};
        uint32_t maxLoc = 0;
        for (const auto &[loc, integer] : p->inputs)
        {
            if (loc < 0 || loc >= 8)
                continue;
            const Attrib &a = vao.a[loc];
            maxLoc = std::max<uint32_t>(maxLoc, static_cast<uint32_t>(loc) + 1u);
            if (!a.on)
            {
                k.vfmt[loc] = integer ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R32G32B32A32_SFLOAT;
                k.vstride[loc] = 0;
                vb[loc] = g.zero;
                continue;
            }
            auto bi = g_buf.find(a.buffer);
            if (bi == g_buf.end() || !bi->second.buf)
            {
                skip("a vertex buffer not known");
                return;
            }
            const VkFormat f = attribFormat(a, integer);
            if (f == VK_FORMAT_UNDEFINED)
            {
                skip("a vertex format not handled");
                return;
            }
            const uint32_t typeSize = a.type == GL_FLOAT ? 4u : 1u;
            k.vfmt[loc] = static_cast<uint32_t>(f);
            k.vstride[loc] = a.stride ? static_cast<uint32_t>(a.stride) : typeSize * static_cast<uint32_t>(a.size);
            k.vrate[loc] = a.divisor ? 1u : 0u;
            vb[loc] = bi->second.buf;
            vo[loc] = a.offset;
            bi->second.lastUse = g.serial;
        }
        static PipeKey lastKey{};
        static VkPipeline lastPipe = VK_NULL_HANDLE;
        const VkPipeline pipe = lastPipe && std::memcmp(&k, &lastKey, sizeof k) == 0 ? lastPipe : pipeFor(k, *p);
        lastKey = k, lastPipe = pipe;
        if (!pipe)
        {
            skip("no pipeline");
            return;
        }
        uint32_t ubo = 0;
        if (!uniformsOf(*p, ubo))
        {
            skip("the uniform ring is full");
            return;
        }
        if (pipe != g_rec.pipe)
        {
            vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            g_rec.pipe = pipe;
        }
        if (!g_rec.setsBound || ubo != g_rec.uboOffset)
        {
            VkDescriptorSet sets[2] = {g.set0, g.set1[g.cur]};
            vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, g.layout, 0, 2, sets, 1, &ubo);
            g_rec.setsBound = true;
            g_rec.uboOffset = ubo;
        }
        if (!g_rec.pcValid || std::memcmp(pc, g_rec.pc, sizeof pc) != 0)
        {
            vkCmdPushConstants(c, g.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, pc);
            std::memcpy(g_rec.pc, pc, sizeof pc);
            g_rec.pcValid = true;
        }
        if (maxLoc && (std::memcmp(vb, g_rec.vb, sizeof(VkBuffer) * maxLoc) != 0 || std::memcmp(vo, g_rec.vbOff, sizeof(VkDeviceSize) * maxLoc) != 0))
        {
            // (a location the program doesn't read: the zero buffer)
            for (uint32_t i = 0; i < maxLoc; ++i)
                if (!vb[i])
                    vb[i] = g.zero;
            vkCmdBindVertexBuffers(c, 0, maxLoc, vb, vo);
            std::memcpy(g_rec.vb, vb, sizeof(VkBuffer) * maxLoc);
            std::memcpy(g_rec.vbOff, vo, sizeof(VkDeviceSize) * maxLoc);
        }
        // dynamic state
        VkViewport vp{static_cast<float>(g_st.vp[0]), static_cast<float>(g_st.vp[1]), static_cast<float>(g_st.vp[2]), static_cast<float>(g_st.vp[3]), 0.0f, 1.0f};
        {
            // a swapchain image: GL's rows from the bottom, so the picture goes in turned over
            if (g_rec.flipY)
                vp.y = static_cast<float>(g_rec.extentH) - vp.y, vp.height = -vp.height;
        }
        const bool fresh = g_rec.dyn == 0;
        if (fresh || std::memcmp(&vp, &g_rec.vp, sizeof vp) != 0)
        {
            vkCmdSetViewport(c, 0, 1, &vp);
            g_rec.vp = vp;
        }
        if (fresh)
        {
            VkRect2D sc{{0, 0}, {g_rec.extentW, g_rec.extentH}};
            vkCmdSetScissor(c, 0, 1, &sc);
            vkCmdSetFrontFace(c, VK_FRONT_FACE_CLOCKWISE); // GL's counter-clockwise front, the same rows (Vulkan's area has the other sign)
        }
        const VkCompareOp dcmp = cmpOf(g_st.depthFunc);
        if (fresh || g_rec.dt != g_st.depthTest)
            vkCmdSetDepthTestEnable(c, g_st.depthTest), g_rec.dt = g_st.depthTest;
        if (fresh || g_rec.dw != g_st.depthMask)
            vkCmdSetDepthWriteEnable(c, g_st.depthMask), g_rec.dw = g_st.depthMask;
        if (fresh || g_rec.dcmp != dcmp)
            vkCmdSetDepthCompareOp(c, dcmp), g_rec.dcmp = dcmp;
        const VkCullModeFlags cull = g_st.cull ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
        if (fresh || g_rec.cull != cull)
            vkCmdSetCullMode(c, cull), g_rec.cull = cull;
        if (fresh || g_rec.st != g_st.stencilTest)
            vkCmdSetStencilTestEnable(c, g_st.stencilTest), g_rec.st = g_st.stencilTest;
        for (int f = 0; f < 2; ++f)
        {
            const VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
            const uint32_t cm = g_st.smask[f] & 0xFFu, wm = g_st.swrite[f] & 0xFFu, ref = static_cast<uint32_t>(g_st.sref[f]) & 0xFFu;
            if (fresh || g_rec.scm[f] != cm)
                vkCmdSetStencilCompareMask(c, face, cm), g_rec.scm[f] = cm;
            if (fresh || g_rec.swm[f] != wm)
                vkCmdSetStencilWriteMask(c, face, wm), g_rec.swm[f] = wm;
            if (fresh || g_rec.sref[f] != ref)
                vkCmdSetStencilReference(c, face, ref), g_rec.sref[f] = ref;
            const VkStencilOp o[3] = {sopOf(g_st.sfail[f]), sopOf(g_st.spass[f]), sopOf(g_st.szfail[f])};
            const VkCompareOp sc = cmpOf(g_st.sfunc[f]);
            if (fresh || std::memcmp(o, g_rec.sops[f], sizeof o) != 0 || g_rec.scmp[f] != sc)
            {
                vkCmdSetStencilOp(c, face, o[0], o[1], o[2], sc);
                std::memcpy(g_rec.sops[f], o, sizeof o);
                g_rec.scmp[f] = sc;
            }
        }
        g_rec.dyn = 1;
        if (indexed)
        {
            auto bi = g_buf.find(vao.elements);
            if (bi == g_buf.end() || !bi->second.buf)
            {
                skip("no element buffer");
                return;
            }
            bi->second.lastUse = g.serial;
            if (bi->second.buf != g_rec.ib)
            {
                vkCmdBindIndexBuffer(c, bi->second.buf, 0, VK_INDEX_TYPE_UINT32);
                g_rec.ib = bi->second.buf;
            }
            vkCmdDrawIndexed(c, count, instances, first, 0, baseInstance);
        }
        else
            vkCmdDraw(c, count, instances, first, baseInstance);
        if (g_rec.passRec >= 0 && g_rec.draws == 0)
        {
            auto mode = p->vals.find("uMode");
            slot().passRecs[static_cast<size_t>(g_rec.passRec)].label = p->id * 100u + (mode != p->vals.end() && !mode->second.empty() ? mode->second[0] % 100u : 99u);
        }
        ++g_passDraws;
        ++g_scope.draws;
        ++g_stats.draws;
        ++g_rec.draws;
    }
    bool frameScope()
    {
        static const bool world = std::getenv("SOTC_VK_SCOPE") && std::strcmp(std::getenv("SOTC_VK_SCOPE"), "world") == 0;
        return !world;
    }
    bool capturing() { return g.ready && (g_glOff || (g_inFrame && (g_inPass || frameScope()))); }
    // A new pass when the framebuffer changes (before anything of it is resolved or seeded).
    void scopeFor(GLuint fbo)
    {
        if (g_scope.open && g_scope.fbo == fbo)
            return;
        scopeEnd();
        g_scope.open = true;
        g_scope.fbo = fbo;
        g_scope.draws = 0;
        g_scope.index = ++g_passInFrame;
        g_scope.what = g_inPass ? g_passWhat : "fx";
        ++g_passIndex;
    }
    struct Timed
    {
        double t0;
        Timed() : t0(nowS()) {}
        ~Timed() { g_stats.frameCpu += nowS() - t0; }
    };
}

Mode mode()
{
    if (!g_modeRead)
    {
        g_modeRead = true;
        const char *e = std::getenv("SOTC_VK");
        if (e && std::strcmp(e, "check") == 0)
            g_mode = Mode::Check;
        else if (e && std::strcmp(e, "shadow") == 0)
            g_mode = Mode::Shadow;
        else if (e && std::strcmp(e, "timing") == 0)
            g_mode = Mode::Timing;
        else if (e && std::strcmp(e, "1") == 0)
            g_mode = Mode::Present;
        if (g_mode != Mode::Off)
        {
            std::fprintf(stderr, "[vk] SOTC_VK=%s: %s\n", e, g_mode == Mode::Present ? "the eyes drawn and presented on Vulkan" : "the stereo render replayed on Vulkan too");
            if (g_mode != Mode::Present)
                init(); // (presenting: the device comes from the OpenXR runtime, initForXr)
        }
    }
    return g_mode;
}

void frameBegin(uint64_t index, const char *what)
{
    if (!on() || !init() || g_inFrame)
        return;
    g_inFrame = true;
    g_frameIndex = index;
    g_frameWhat = what;
    static const uint64_t every = std::getenv("SOTC_VK_CHECK_EVERY") ? std::strtoull(std::getenv("SOTC_VK_CHECK_EVERY"), nullptr, 10) : 600u;
    const bool stereo = std::strcmp(what, "stereo") == 0;
    static uint64_t others = 0;
    if (stereo)
        ++g_stereoFrames;
    else
        ++others;
    // (the HUD's and the cinema's renders checked every so often too, counted apart)
    g_checkFrame = mode() == Mode::Check && every && (stereo ? g_stereoFrames % every == 0u : others % (every / 4u + 1u) == 0u);
    g_framePasses = g_frameDraws = g_passInFrame = 0;
    g_fovCand = 0;
    g_rendOrd = stereo ? 0u : 300u; // (the other renders' ordinals aren't kept: 300 on is past g_lastDraws)
    {
        static const uint64_t plogEvery = std::getenv("SOTC_VK_PASS_LOG") ? std::strtoull(std::getenv("SOTC_VK_PASS_LOG"), nullptr, 10) : 0u;
        g_plog = stereo && plogEvery && g_stereoFrames % plogEvery == 0u;
        if (g_plog)
            std::fprintf(stderr, "[vk-plog] stereo frame %llu\n", static_cast<unsigned long long>(g_stereoFrames));
        g_plogBetween.clear();
    }
    if (stereo)
        ++g_passFrames, ++g_fov.frames;
    g_stats.frameCpu = 0;
    Timed t;
    VkCommandBuffer c = cmd();
    Slot &s = slot();
    vkCmdResetQueryPool(c, s.queries, 0, 2);
    vkCmdWriteTimestamp(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s.queries, 0);
    s.timed = true;
}
void frameEnd()
{
    if (!g_inFrame)
        return;
    scopeEnd();
    g_inFrame = false;
    g_inPass = false;
    {
        Timed t;
        endRendering("the frame ends");
        if (g_plog && !g_plogBetween.empty())
            std::fprintf(stderr, "[vk-plog]%s (the frame ends)\n", g_plogBetween.c_str());
        g_plog = false;
        Slot &s = slot();
        if (g.recording && s.timed)
            vkCmdWriteTimestamp(cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s.queries, 1);
        submit(false);
    }
    g_stats.cpu += g_stats.frameCpu;
    g_stats.cpuMax = std::max(g_stats.cpuMax, g_stats.frameCpu);
    ++g_stats.frames;
    report();
}
void setFoveation(const Foveation &f)
{
    g_fov.want = f;
    if (!g_fov.available)
        g_fov.want.level = 0;
}
bool foveationAvailable() { return g_fov.available; }
void passBegin(const char *what)
{
    if (!g_inFrame || !g.ready)
        return;
    g_inPass = true;
    g_passWhat = what;
    ++g_passIndex;
    ++g_passInFrame;
    g_passDraws = 0;
}
void passEnd()
{
    if (!g_inPass)
        return;
    Timed t;
    g_inPass = false;
    ++g_stats.passes;
    g_frameDraws += g_passDraws;
    scopeEnd();
}
void bufferWrite(GLuint buffer, size_t offset, const void *data, size_t bytes)
{
    if (!on())
        return;
    auto it = g_buf.find(buffer);
    if (it == g_buf.end() || !it->second.map || offset + bytes > it->second.size)
        return;
    std::memcpy(it->second.map + offset, data, bytes);
}
void textureLevels(GLuint texture, uint32_t levels)
{
    if (!on())
        return;
    Tex &t = g_tex[texture];
    if (t.levelsHint != levels)
    {
        t.levelsHint = levels;
        if (t.image && t.vkLevels < levels)
            freeImage(t);
    }
}
void report()
{
    if (g_stats.frames < 600u)
        return;
    const double f = static_cast<double>(g_stats.frames);
    std::string why;
    for (auto &[k, v] : g_stats.skipWhy)
        why += " " + k + ": " + std::to_string(v) + ";";
    std::fprintf(stderr,
                 "[vk] %llu stereo frames: %.0f draws and %.1f passes a frame on Vulkan, its CPU %.2f ms a frame (max %.2f), GPU %.2f ms a frame; "
                 "%llu programs (%.0f ms, %llu from the cache, %llu failed), %llu pipelines (%.0f ms), %zu textures, %zu buffers; %llu draws not replayed%s\n",
                 static_cast<unsigned long long>(g_stats.frames), g_stats.draws / f, g_stats.passes / f, g_stats.cpu * 1e3 / f, g_stats.cpuMax * 1e3,
                 g_stats.gpuFrames ? g_stats.gpu / g_stats.gpuFrames : 0.0, static_cast<unsigned long long>(g_stats.progsMade), g_stats.progMs,
                 static_cast<unsigned long long>(g_stats.progsCached), static_cast<unsigned long long>(g_stats.progsFailed), static_cast<unsigned long long>(g_stats.pipesMade), g_stats.pipeMs, g_tex.size(), g_buf.size(),
                 static_cast<unsigned long long>(g_stats.skipped), why.c_str());
    if (!g_ends.empty())
    {
        std::string e;
        for (auto &[k, v] : g_ends)
            e += " " + k + ": " + std::to_string(v) + ";";
        std::fprintf(stderr, "[vk] renderings ended over %llu stereo frames:%s; buffers made %llu, reused %llu, %zu MB kept; layer clears folded into load ops %llu, as commands %llu\n",
                     static_cast<unsigned long long>(g_stats.frames), e.c_str(), static_cast<unsigned long long>(g_bufAllocs),
                     static_cast<unsigned long long>(g_bufReused), g_recycledBytes >> 20, static_cast<unsigned long long>(g_heldFolded),
                     static_cast<unsigned long long>(g_heldFlushed));
        g_bufAllocs = g_bufReused = 0;
        g_heldFolded = g_heldFlushed = 0;
        g_ends.clear();
    }
    if (!g_passAgg.empty() && g_passFrames)
    {
        // SOTC_VK_PASS_TIMES: per stereo frame, each rendering in order (size, multiview, depth, the map, draws, GPU ms)
        const double pf = static_cast<double>(g_passFrames);
        double total = 0, mapped = 0, world = 0, fx = 0, small = 0, others = 0;
        std::string line;
        for (auto &[ord, a] : g_passAgg)
        {
            const double ms = a.ms / pf;
            if (ord >= 1000u)
            {
                others += ms;
                continue;
            }
            total += ms;
            if (a.fdm)
                mapped += ms;
            if (a.mv && a.depth && a.w >= 512u)
                world += ms;
            else if (a.w >= 512u)
                fx += ms;
            else
                small += ms;
            char b[128];
            std::snprintf(b, sizeof b, " #%u %ux%u%s%s%s p%u/%u %.0f %.3f;", ord, a.w, a.h, a.mv ? " mv" : "", a.depth ? " d" : "", a.fdm ? " map" : "", a.label / 100u,
                          a.label % 100u, a.n ? static_cast<double>(a.draws) / a.n : 0.0, a.n ? a.ms / a.n : 0.0);
            line += b;
        }
        std::fprintf(stderr, "[vk-pass] %llu stereo frames, GPU ms a frame: renderings %.2f (eye-sized multiview with depth %.2f, with the map %.2f; other eye-sized %.2f; "
                             "smaller %.2f), the HUD and cinema renders %.2f; each (draws, ms a rendering):%s\n",
                     static_cast<unsigned long long>(g_passFrames), total, world, mapped, fx, small, others, line.c_str());
        g_passAgg.clear();
        g_passFrames = 0;
    }
    if (g_fov.available && g_fov.frames)
    {
        std::fprintf(stderr, "[vk-fov] %llu stereo frames: %llu passes with the map (%.2f a frame), %llu at another size; maps built %llu (%.3f ms on average, %.3f max), "
                             "changed %llu (texel changes %llu finer, %llu coarser, %llu undone within 0.2 s); fragments %.1f%% of the pixels on average in the mapped passes\n",
                     static_cast<unsigned long long>(g_fov.frames), static_cast<unsigned long long>(g_fov.passes), g_fov.passes / static_cast<double>(g_fov.frames),
                     static_cast<unsigned long long>(g_fov.full), static_cast<unsigned long long>(g_fov.builds), g_fov.builds ? g_fov.buildMs / g_fov.builds : 0.0,
                     g_fov.buildMax, static_cast<unsigned long long>(g_fov.changed), static_cast<unsigned long long>(g_fov.finer),
                     static_cast<unsigned long long>(g_fov.coarser), static_cast<unsigned long long>(g_fov.flips), g_fov.shadedN ? g_fov.shadedSum / g_fov.shadedN : 0.0);
        g_fov.frames = g_fov.passes = g_fov.full = g_fov.builds = g_fov.changed = g_fov.shadedN = 0;
        g_fov.finer = g_fov.coarser = g_fov.flips = 0;
        g_fov.buildMs = g_fov.buildMax = g_fov.shadedSum = 0;
    }
    if (g_stats.pipesMade)
        savePipelineCache(); // (a run can end at any time: what was made so far is kept)
    const auto keep = g_stats.skipWhy;
    g_stats = Stats{};
    for (auto &[k, v] : keep)
        g_stats.skipWhy[k] = 0, (void)v;
}

// ---- the wrappers ----
void GenTextures(GLsizei n, GLuint *t)
{
    if (fwd()) ::glGenTextures(n, t);
    else
        for (GLsizei i = 0; i < n; ++i)
            t[i] = g_nextName++;
    if (on())
        for (GLsizei i = 0; i < n; ++i)
            g_tex[t[i]] = Tex{};
}
void DeleteTextures(GLsizei n, const GLuint *t)
{
    if (fwd()) ::glDeleteTextures(n, t);
    if (!on())
        return;
    for (GLsizei i = 0; i < n; ++i)
    {
        auto it = g_tex.find(t[i]);
        if (it == g_tex.end())
            continue;
        if (g.ready)
        {
            freeImage(it->second);
            releaseSlots(it->second);
            VkImageView v = it->second.sampleView, a = it->second.attachView;
            if (v || a)
                later([v, a] { if (v) vkDestroyImageView(g.dev, v, nullptr); if (a) vkDestroyImageView(g.dev, a, nullptr); });
        }
        g_tex.erase(it);
        for (auto &u : g_bound)
            for (GLuint &b : u)
                if (b == t[i])
                    b = 0;
    }
}
void BindTexture(GLenum target, GLuint t)
{
    if (fwd()) ::glBindTexture(target, t);
    if (!on())
        return;
    const int k = target == GL_TEXTURE_2D_ARRAY ? 1 : target == GL_TEXTURE_BUFFER ? 2 : 0;
    if (g_unit < 16)
        g_bound[g_unit][k] = t;
    if (t)
    {
        Tex &x = g_tex[t];
        if (!x.target)
            x.target = target;
    }
}
void ActiveTexture(GLenum unit)
{
    if (fwd()) ::glActiveTexture(unit);
    g_unit = unit - GL_TEXTURE0;
}
static Tex *boundTex(GLenum target)
{
    const int k = target == GL_TEXTURE_2D_ARRAY ? 1 : target == GL_TEXTURE_BUFFER ? 2 : 0;
    const GLuint n = g_unit < 16 ? g_bound[g_unit][k] : 0;
    return n ? &g_tex[n] : nullptr;
}
static void uploadLevel(Tex &t, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, const void *data)
{
    if (!g.ready || !data || !makeImage(t) || static_cast<uint32_t>(level) >= t.vkLevels)
        return;
    cmd();
    // an image nothing recorded so far uses: its upload ahead of the frame's passes, which go on uncut
    const bool ahead = t.useSerial != slot().serial;
    if (!ahead)
    {
        endRendering("an upload to a texture already drawn with");
        flushClears();
    }
    const size_t bytes = static_cast<size_t>(w) * h * 4u;
    VkBuffer sb = VK_NULL_HANDLE;
    VkDeviceSize off = 0;
    uint8_t *p = stage(bytes, sb, off);
    if (!p)
        return;
    std::memcpy(p, data, bytes);
    VkBufferImageCopy c{};
    c.bufferOffset = off;
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, static_cast<uint32_t>(level), 0, 1};
    c.imageOffset = {x, y, 0};
    c.imageExtent = {static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1};
    vkCmdCopyBufferToImage(ahead ? preCmd() : cmd(), sb, t.image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    ++g_stats.uploads;
    g_stats.uploadBytes += bytes;
    size_t pending = 0;
    for (const auto &c : slot().staging)
        pending += c.used;
    if (!g_inFrame && pending > (48u << 20))
        submit(false); // (the uploads outside stereo frames: the cinema, menus, loading)
}
void TexImage2D(GLenum target, GLint level, GLint internal, GLsizei w, GLsizei h, GLint border, GLenum format, GLenum type, const void *data)
{
    if (fwd()) ::glTexImage2D(target, level, internal, w, h, border, format, type, data);
    if (!on() || target != GL_TEXTURE_2D)
        return;
    Tex *t = boundTex(target);
    if (!t)
        return;
    if (level == 0)
    {
        const bool same = t->w == static_cast<uint32_t>(w) && t->h == static_cast<uint32_t>(h) && t->internal == static_cast<GLenum>(internal) && t->layers == 1;
        if (!same)
        {
            if (g.ready)
                freeImage(*t);
            t->w = static_cast<uint32_t>(w), t->h = static_cast<uint32_t>(h), t->internal = static_cast<GLenum>(internal), t->layers = 1;
            t->levels = 1;
        }
    }
    else
    {
        t->levels = std::max(t->levels, static_cast<uint32_t>(level) + 1u);
        if (t->image && t->levels > t->vkLevels)
        {
            freeImage(*t); // (more levels than it was made with: made again; the levels given so far are lost: logged)
            skip("a texture's levels came after its image was made");
        }
    }
    if (format == GL_RGBA && type == GL_UNSIGNED_BYTE)
        uploadLevel(*t, level, 0, 0, w, h, data);
}
void TexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, const void *data)
{
    if (fwd()) ::glTexSubImage2D(target, level, x, y, w, h, format, type, data);
    if (!on() || target != GL_TEXTURE_2D)
        return;
    if (Tex *t = boundTex(target))
        if (format == GL_RGBA && type == GL_UNSIGNED_BYTE)
            uploadLevel(*t, level, x, y, w, h, data);
}
void TexParameteri(GLenum target, GLenum pname, GLint value)
{
    if (fwd()) ::glTexParameteri(target, pname, value);
    if (!on())
        return;
    Tex *t = boundTex(target);
    if (!t)
        return;
    for (uint64_t &e : t->fastEpoch)
        e = 0;
    switch (pname)
    {
    case GL_TEXTURE_MIN_FILTER: t->minF = value; break;
    case GL_TEXTURE_MAG_FILTER: t->magF = value; break;
    case GL_TEXTURE_WRAP_S: t->wrapS = value; break;
    case GL_TEXTURE_WRAP_T: t->wrapT = value; break;
    case GL_TEXTURE_MAX_LEVEL: t->maxLevel = value; break;
    case GL_DEPTH_STENCIL_TEXTURE_MODE: t->dsMode = value; break;
    default: break;
    }
}
void TexBuffer(GLenum target, GLenum internal, GLuint buffer)
{
    if (fwd()) ::glTexBuffer(target, internal, buffer);
    if (!on())
        return;
    if (Tex *t = boundTex(target))
        t->target = GL_TEXTURE_BUFFER, t->internal = internal, t->buffer = buffer;
}
void TexStorage3D(GLenum target, GLsizei levels, GLenum internal, GLsizei w, GLsizei h, GLsizei d)
{
    if (fwd()) g_glTexStorage3D(target, levels, internal, w, h, d);
    if (!on())
        return;
    if (Tex *t = boundTex(target))
    {
        if (g.ready)
            freeImage(*t);
        t->target = target, t->internal = internal, t->w = static_cast<uint32_t>(w), t->h = static_cast<uint32_t>(h), t->layers = static_cast<uint32_t>(d);
        t->levels = static_cast<uint32_t>(levels);
    }
}
void TextureView(GLuint view, GLenum target, GLuint orig, GLenum internal, GLuint minLevel, GLuint levels, GLuint minLayer, GLuint layers)
{
    if (fwd()) g_glTextureView(view, target, orig, internal, minLevel, levels, minLayer, layers);
    if (!on())
        return;
    Tex &t = g_tex[view];
    t.view = true, t.orig = orig, t.layer = minLayer, t.target = target, t.internal = internal;
    (void)levels, (void)layers;
}
void GenBuffers(GLsizei n, GLuint *b)
{
    if (fwd()) ::glGenBuffers(n, b);
    else
        for (GLsizei i = 0; i < n; ++i)
            b[i] = g_nextName++;
    if (on())
        for (GLsizei i = 0; i < n; ++i)
            g_buf[b[i]] = Buf{};
}
void DeleteBuffers(GLsizei n, const GLuint *b)
{
    if (fwd()) ::glDeleteBuffers(n, b);
    if (!on())
        return;
    for (GLsizei i = 0; i < n; ++i)
    {
        auto it = g_buf.find(b[i]);
        if (it == g_buf.end())
            continue;
        if (g.ready)
            bufAlloc(it->second, 0);
        g_buf.erase(it);
    }
}
void BindBuffer(GLenum target, GLuint b)
{
    if (fwd()) ::glBindBuffer(target, b);
    if (!on())
        return;
    if (target == GL_ARRAY_BUFFER)
        g_bufBind[0] = b;
    else if (target == GL_ELEMENT_ARRAY_BUFFER)
        g_vao[g_curVao].elements = b;
    else if (target == GL_TEXTURE_BUFFER)
        g_bufBind[2] = b;
    else if (target == GL_COPY_READ_BUFFER)
        g_bufBind[4] = b;
    else if (target == GL_COPY_WRITE_BUFFER)
        g_bufBind[5] = b;
}
// GL copies between buffers on the GPU (the renderer's run copies and pool moves): the mirrors are mapped, so the same
// bytes are copied on the CPU, in GL's order.
void CopyBufferSubData(GLenum readTarget, GLenum writeTarget, GLintptr readOffset, GLintptr writeOffset, GLsizeiptr size)
{
    if (fwd()) ::glCopyBufferSubData(readTarget, writeTarget, readOffset, writeOffset, size);
    if (!on())
        return;
    Buf *from = bufBound(readTarget), *to = bufBound(writeTarget);
    if (!from || !to || !from->map || !to->map || static_cast<size_t>(readOffset + size) > from->size || static_cast<size_t>(writeOffset + size) > to->size)
    {
        skip("a buffer copy not mirrored");
        return;
    }
    std::memmove(to->map + writeOffset, from->map + readOffset, static_cast<size_t>(size));
}
void BufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage)
{
    if (fwd()) ::glBufferData(target, size, data, usage);
    if (!on() || !init())
        return;
    Buf *b = bufBound(target);
    if (!b)
        return;
    // orphaned as GL does when the GPU may still read it, else written in place
    if (!b->buf || static_cast<size_t>(size) > b->cap || b->lastUse > g.completed)
        bufAlloc(*b, static_cast<size_t>(size));
    else
        b->size = static_cast<size_t>(size); // (its own buffer again, the GPU done with it)
    if (data && b->map)
        std::memcpy(b->map, data, static_cast<size_t>(size));
}
void BufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data)
{
    if (fwd()) ::glBufferSubData(target, offset, size, data);
    if (!on())
        return;
    Buf *b = bufBound(target);
    if (b && b->map && static_cast<size_t>(offset + size) <= b->size)
        std::memcpy(b->map + offset, data, static_cast<size_t>(size));
}
void BufferStorage(GLenum target, GLsizeiptr size, const void *data, GLbitfield flags)
{
    if (fwd()) g_glBufferStorage(target, size, data, flags);
    if (!on() || !init())
        return;
    if (Buf *b = bufBound(target))
    {
        bufAlloc(*b, static_cast<size_t>(size));
        if (data && b->map)
            std::memcpy(b->map, data, static_cast<size_t>(size));
    }
}
void GenFramebuffers(GLsizei n, GLuint *f)
{
    if (fwd()) ::glGenFramebuffers(n, f);
    else
        for (GLsizei i = 0; i < n; ++i)
            f[i] = g_nextName++;
    if (on())
        for (GLsizei i = 0; i < n; ++i)
            g_fbo[f[i]] = Fbo{};
}
void DeleteFramebuffers(GLsizei n, const GLuint *f)
{
    if (fwd()) ::glDeleteFramebuffers(n, f);
    if (on())
        for (GLsizei i = 0; i < n; ++i)
            g_fbo.erase(f[i]);
}
void BindFramebuffer(GLenum target, GLuint f)
{
    if (fwd()) ::glBindFramebuffer(target, f);
    if (on() && (target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER))
        g_curFbo = f;
}
void FramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint t, GLint level)
{
    if (fwd()) ::glFramebufferTexture2D(target, attachment, textarget, t, level);
    if (!on())
        return;
    Fbo &f = g_fbo[g_curFbo];
    if (Tex *x = texOf(t))
        (x->view ? g_tex[x->orig] : *x).rt = true;
    if (attachment == GL_COLOR_ATTACHMENT0)
        f.color = t, f.colorViews = 0;
    else if (attachment == GL_DEPTH_STENCIL_ATTACHMENT || attachment == GL_DEPTH_ATTACHMENT)
        f.depth = t, f.depthViews = 0;
}
void FramebufferTextureMultiview(GLenum target, GLenum attachment, GLuint t, GLint level, GLint baseView, GLsizei views)
{
    if (fwd()) g_glFbMultiview(target, attachment, t, level, baseView, views);
    if (!on())
        return;
    Fbo &f = g_fbo[g_curFbo];
    if (Tex *x = texOf(t))
        x->rt = true;
    if (attachment == GL_COLOR_ATTACHMENT0)
        f.color = t, f.colorViews = views;
    else if (attachment == GL_DEPTH_STENCIL_ATTACHMENT || attachment == GL_DEPTH_ATTACHMENT)
        f.depth = t, f.depthViews = views;
}
GLuint CreateShader(GLenum type)
{
    const GLuint s = fwd() ? ::glCreateShader(type) : g_nextName++;
    if (on())
        g_shader[s].type = type;
    return s;
}
void ShaderSource(GLuint s, GLsizei count, const GLchar *const *strings, const GLint *lengths)
{
    if (fwd()) ::glShaderSource(s, count, strings, lengths);
    if (!on())
        return;
    std::string src;
    for (GLsizei i = 0; i < count; ++i)
        src += lengths && lengths[i] >= 0 ? std::string(strings[i], static_cast<size_t>(lengths[i])) : std::string(strings[i]);
    g_shader[s].src = src;
}
GLuint CreateProgram()
{
    const GLuint p = fwd() ? ::glCreateProgram() : g_nextName++;
    if (on())
        g_prog[p] = Program{};
    return p;
}
void AttachShader(GLuint p, GLuint s)
{
    if (fwd()) ::glAttachShader(p, s);
    if (on())
        g_prog[p].shaders.push_back(s);
}
void BindAttribLocation(GLuint p, GLuint index, const GLchar *name)
{
    if (fwd()) ::glBindAttribLocation(p, index, name);
}
void LinkProgram(GLuint p)
{
    if (fwd()) ::glLinkProgram(p);
    else if (on() && g.ready)
    {
        // GL off: compiled now (so the locations come from what the program really reads, as GL's do)
        auto it = g_prog.find(p);
        if (it != g_prog.end())
            build(p, it->second);
    }
}
void UseProgram(GLuint p)
{
    if (fwd()) ::glUseProgram(p);
    g_curProgram = p;
}
GLint GetUniformLocation(GLuint p, const GLchar *name)
{
    GLint loc = -1;
    if (fwd())
        loc = ::glGetUniformLocation(p, name);
    else
    {
        // a location of our own for each uniform the program reads (arrays: 256 apart), -1 for one it doesn't
        std::string n = name;
        const size_t br = n.find('[');
        if (br != std::string::npos)
            n.resize(br);
        Program &pr = g_prog[p];
        for (size_t i = 0; i < pr.unis.size() && loc < 0; ++i)
            if (pr.unis[i].name == n)
                loc = static_cast<GLint>((i + 1u) * 256u);
        for (size_t i = 0; i < pr.samplers.size() && loc < 0; ++i)
            if (pr.samplers[i].name == n)
                loc = static_cast<GLint>((pr.unis.size() + i + 1u) * 256u);
    }
    if (on() && loc >= 0)
    {
        std::string n = name;
        const size_t br = n.find('[');
        if (br != std::string::npos)
            n.resize(br);
        g_prog[p].locName[loc] = n;
    }
    return loc;
}
void Uniform1i(GLint loc, GLint v)
{
    if (fwd()) ::glUniform1i(loc, v);
    if (on())
        setUniform(loc, reinterpret_cast<const uint32_t *>(&v), 1, 1);
}
void Uniform1f(GLint loc, GLfloat v)
{
    if (fwd()) ::glUniform1f(loc, v);
    if (on())
        setUniform(loc, reinterpret_cast<const uint32_t *>(&v), 1, 1);
}
void Uniform2f(GLint loc, GLfloat a, GLfloat b)
{
    if (fwd()) ::glUniform2f(loc, a, b);
    const float v[2] = {a, b};
    if (on())
        setUniform(loc, reinterpret_cast<const uint32_t *>(v), 2, 1);
}
void Uniform4f(GLint loc, GLfloat a, GLfloat b, GLfloat c, GLfloat d)
{
    if (fwd()) ::glUniform4f(loc, a, b, c, d);
    const float v[4] = {a, b, c, d};
    if (on())
        setUniform(loc, reinterpret_cast<const uint32_t *>(v), 4, 1);
}
void Uniform1fv(GLint loc, GLsizei n, const GLfloat *v)
{
    if (fwd()) ::glUniform1fv(loc, n, v);
    if (on())
        setUniform(loc, reinterpret_cast<const uint32_t *>(v), 1, n);
}
void Uniform2fv(GLint loc, GLsizei n, const GLfloat *v)
{
    if (fwd()) ::glUniform2fv(loc, n, v);
    if (on())
        setUniform(loc, reinterpret_cast<const uint32_t *>(v), 2, n);
}
void Uniform4fv(GLint loc, GLsizei n, const GLfloat *v)
{
    if (fwd()) ::glUniform4fv(loc, n, v);
    if (on())
        setUniform(loc, reinterpret_cast<const uint32_t *>(v), 4, n);
}
void BindVertexArray(GLuint a)
{
    if (fwd()) ::glBindVertexArray(a);
    g_curVao = a;
}
void VertexAttribPointer(GLuint i, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *offset)
{
    if (fwd()) ::glVertexAttribPointer(i, size, type, norm, stride, offset);
    if (!on() || i >= 8)
        return;
    Attrib &a = g_vao[g_curVao].a[i];
    a.buffer = g_bufBind[0], a.size = size, a.type = type, a.norm = norm != GL_FALSE, a.stride = stride, a.offset = reinterpret_cast<size_t>(offset);
}
void EnableVertexAttribArray(GLuint i)
{
    if (fwd()) ::glEnableVertexAttribArray(i);
    if (on() && i < 8)
        g_vao[g_curVao].a[i].on = true;
}
void DisableVertexAttribArray(GLuint i)
{
    if (fwd()) ::glDisableVertexAttribArray(i);
    if (on() && i < 8)
        g_vao[g_curVao].a[i].on = false;
}
void VertexAttribDivisor(GLuint i, GLuint d)
{
    if (fwd()) ::glVertexAttribDivisor(i, d);
    if (on() && i < 8)
        g_vao[g_curVao].a[i].divisor = d;
}
static void cap(GLenum c, bool v)
{
    switch (c)
    {
    case GL_BLEND: g_st.blend = v; break;
    case GL_DEPTH_TEST: g_st.depthTest = v; break;
    case GL_STENCIL_TEST: g_st.stencilTest = v; break;
    case GL_CULL_FACE: g_st.cull = v; break;
    case GL_DEPTH_CLAMP: g_st.depthClamp = v; break;
    case GL_SCISSOR_TEST: g_st.scissor = v; break;
    default: break;
    }
}
void Enable(GLenum c)
{
    if (fwd()) ::glEnable(c);
    cap(c, true);
}
void Disable(GLenum c)
{
    if (fwd()) ::glDisable(c);
    cap(c, false);
}
void BlendFunc(GLenum s, GLenum d)
{
    if (fwd()) ::glBlendFunc(s, d);
    g_st.bsrc = g_st.bsrcA = s, g_st.bdst = g_st.bdstA = d;
}
void BlendFuncSeparate(GLenum s, GLenum d, GLenum sa, GLenum da)
{
    if (fwd()) ::glBlendFuncSeparate(s, d, sa, da);
    g_st.bsrc = s, g_st.bdst = d, g_st.bsrcA = sa, g_st.bdstA = da;
}
void BlendEquation(GLenum e)
{
    if (fwd()) ::glBlendEquation(e);
    g_st.beq = g_st.beqA = e;
}
void BlendEquationSeparate(GLenum e, GLenum ea)
{
    if (fwd()) ::glBlendEquationSeparate(e, ea);
    g_st.beq = e, g_st.beqA = ea;
}
void ColorMask(GLboolean r, GLboolean gg, GLboolean b, GLboolean a)
{
    if (fwd()) ::glColorMask(r, gg, b, a);
    g_st.cmask[0] = r, g_st.cmask[1] = gg, g_st.cmask[2] = b, g_st.cmask[3] = a;
}
void DepthFunc(GLenum f)
{
    if (fwd()) ::glDepthFunc(f);
    g_st.depthFunc = f;
}
void DepthMask(GLboolean m)
{
    if (fwd()) ::glDepthMask(m);
    g_st.depthMask = m != GL_FALSE;
}
void StencilFunc(GLenum f, GLint ref, GLuint mask)
{
    if (fwd()) ::glStencilFunc(f, ref, mask);
    for (int i = 0; i < 2; ++i)
        g_st.sfunc[i] = f, g_st.sref[i] = ref, g_st.smask[i] = mask;
}
void StencilFuncSeparate(GLenum face, GLenum f, GLint ref, GLuint mask)
{
    if (fwd()) ::glStencilFuncSeparate(face, f, ref, mask);
    for (int i = 0; i < 2; ++i)
        if (face == GL_FRONT_AND_BACK || (i == 0 && face == GL_FRONT) || (i == 1 && face == GL_BACK))
            g_st.sfunc[i] = f, g_st.sref[i] = ref, g_st.smask[i] = mask;
}
void StencilOp(GLenum sf, GLenum df, GLenum dp)
{
    if (fwd()) ::glStencilOp(sf, df, dp);
    for (int i = 0; i < 2; ++i)
        g_st.sfail[i] = sf, g_st.szfail[i] = df, g_st.spass[i] = dp;
}
void StencilOpSeparate(GLenum face, GLenum sf, GLenum df, GLenum dp)
{
    if (fwd()) ::glStencilOpSeparate(face, sf, df, dp);
    for (int i = 0; i < 2; ++i)
        if (face == GL_FRONT_AND_BACK || (i == 0 && face == GL_FRONT) || (i == 1 && face == GL_BACK))
            g_st.sfail[i] = sf, g_st.szfail[i] = df, g_st.spass[i] = dp;
}
void StencilMask(GLuint m)
{
    if (fwd()) ::glStencilMask(m);
    g_st.swrite[0] = g_st.swrite[1] = m;
}
void Viewport(GLint x, GLint y, GLsizei w, GLsizei h)
{
    if (fwd()) ::glViewport(x, y, w, h);
    g_st.vp[0] = x, g_st.vp[1] = y, g_st.vp[2] = w, g_st.vp[3] = h;
}
void ClearColor(GLfloat r, GLfloat gg, GLfloat b, GLfloat a)
{
    if (fwd()) ::glClearColor(r, gg, b, a);
    g_st.clearColor[0] = r, g_st.clearColor[1] = gg, g_st.clearColor[2] = b, g_st.clearColor[3] = a;
}
void ClearDepth(GLdouble d)
{
    if (fwd()) ::glClearDepth(d);
    g_st.clearDepth = d;
}
void ClearStencil(GLint s)
{
    if (fwd()) ::glClearStencil(s);
    g_st.clearStencil = s;
}
void Clear(GLbitfield mask)
{
    if (capturing())
    {
        Timed t;
        clearNow(mask); // (a checked pass seeds its targets from GL first, before GL clears)
    }
    if (fwd()) ::glClear(mask);
}
// Each draw goes to Vulkan before GL (a check seeds the pass from GL's pictures as they are before it).
void DrawArrays(GLenum mode, GLint first, GLsizei count)
{
    if (capturing())
    {
        Timed t;
        drawNow(mode, false, static_cast<uint32_t>(count), static_cast<uint32_t>(first), 1, 0);
    }
    if (fwd() && !(g_inPass && g.ready && g_mode == Mode::Timing))
        ::glDrawArrays(mode, first, count);
}
void DrawElements(GLenum mode, GLsizei count, GLenum type, const void *offset)
{
    if (capturing())
    {
        Timed t;
        if (type == GL_UNSIGNED_INT)
            drawNow(mode, true, static_cast<uint32_t>(count), static_cast<uint32_t>(reinterpret_cast<uintptr_t>(offset) / 4u), 1, 0);
        else
            skip("16-bit indices");
    }
    if (fwd() && !(g_inPass && g.ready && g_mode == Mode::Timing))
        ::glDrawElements(mode, count, type, offset);
}
void DrawArraysInstancedBaseInstance(GLenum mode, GLint first, GLsizei count, GLsizei instances, GLuint base)
{
    if (capturing())
    {
        Timed t;
        drawNow(mode, false, static_cast<uint32_t>(count), static_cast<uint32_t>(first), static_cast<uint32_t>(instances), base);
    }
    if (fwd() && !(g_inPass && g.ready && g_mode == Mode::Timing))
        g_glDrawArraysBI(mode, first, count, instances, base);
}
void DrawElementsInstancedBaseInstance(GLenum mode, GLsizei count, GLenum type, const void *offset, GLsizei instances, GLuint base)
{
    if (capturing())
    {
        Timed t;
        if (type == GL_UNSIGNED_INT)
            drawNow(mode, true, static_cast<uint32_t>(count), static_cast<uint32_t>(reinterpret_cast<uintptr_t>(offset) / 4u), static_cast<uint32_t>(instances), base);
        else
            skip("16-bit indices");
    }
    if (fwd() && !(g_inPass && g.ready && g_mode == Mode::Timing))
        g_glDrawElementsBI(mode, count, type, offset, instances, base);
}
void *proc(const char *name, void *gl)
{
    if (!gl || !on())
        return gl;
    const std::string n = name;
    if (n == "glTexStorage3D")
        return g_glTexStorage3D = reinterpret_cast<decltype(g_glTexStorage3D)>(gl), reinterpret_cast<void *>(&TexStorage3D);
    if (n == "glTextureView")
        return g_glTextureView = reinterpret_cast<decltype(g_glTextureView)>(gl), reinterpret_cast<void *>(&TextureView);
    if (n == "glFramebufferTextureMultiviewOVR")
        return g_glFbMultiview = reinterpret_cast<decltype(g_glFbMultiview)>(gl), reinterpret_cast<void *>(&FramebufferTextureMultiview);
    if (n == "glBufferStorage")
        return g_glBufferStorage = reinterpret_cast<decltype(g_glBufferStorage)>(gl), reinterpret_cast<void *>(&BufferStorage);
    if (n == "glDrawArraysInstancedBaseInstance")
        return g_glDrawArraysBI = reinterpret_cast<decltype(g_glDrawArraysBI)>(gl), reinterpret_cast<void *>(&DrawArraysInstancedBaseInstance);
    if (n == "glDrawElementsInstancedBaseInstance")
        return g_glDrawElementsBI = reinterpret_cast<decltype(g_glDrawElementsBI)>(gl), reinterpret_cast<void *>(&DrawElementsInstancedBaseInstance);
    return gl;
}

// ---- presenting ----
bool present() { return g_glOff; }
void disable()
{
    if (g_mode == Mode::Present && !g.ready)
    {
        std::fprintf(stderr, "[vk] no Vulkan session: the eyes on GL\n");
        g_mode = Mode::Off;
    }
}
bool initForXr(const XrVk &x, void **instance, void **physicalDevice, void **device, uint32_t *queueFamily)
{
    if (mode() != Mode::Present)
        return false;
    g_xr = x;
    if (!init())
    {
        std::fprintf(stderr, "[vk] no Vulkan device through OpenXR: SOTC_VK off, the eyes on GL\n");
        g_mode = Mode::Off;
        return false;
    }
    g_glOff = true;
    *instance = reinterpret_cast<void *>(g.instance);
    *physicalDevice = reinterpret_cast<void *>(g.phys);
    *device = reinterpret_cast<void *>(g.dev);
    *queueFamily = g.family;
    return true;
}
// An acquired swapchain image comes in COLOR_ATTACHMENT_OPTIMAL and goes back the same way (XR_KHR_vulkan_enable2);
// everything here works in GENERAL. Going back: the work so far submitted with it, before xrReleaseSwapchainImage.
void swapchainUse(GLuint name, bool acquired)
{
    Tex *t = texOf(name);
    if (!t || !t->foreign || !g.ready)
        return;
    endRendering("a swapchain image");
    flushClears();
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = acquired ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    b.newLayout = acquired ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = t->image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    if (!acquired)
        submit(false);
}
// The ring log (round 9): the newest submission's serial, and whether one is done on the GPU (1, 0; -1 unknown).
uint64_t lastSubmitted() { return g.ready ? g.serial : 0; }
int submissionDone(uint64_t serial)
{
    if (!g.ready || !serial)
        return -1;
    if (serial <= g.completed)
        return 1;
    for (Slot &sl : g.slots)
        if (sl.serial == serial)
            return !sl.submitted ? -1 : vkGetFenceStatus(g.dev, sl.fence) == VK_SUCCESS ? 1 : 0;
    return -1;
}
// The cinema's depth grid (cine): four host buffers, each a request's texels, read once its submission is done.
namespace
{
    struct DepthGrid
    {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        uint8_t *map = nullptr;
        uint32_t cap = 0, count = 0;
        uint64_t serial = 0, tag = 0;
        bool pending = false;
    };
    DepthGrid g_depthGrid[4];
}
bool depthGrid(GLuint name, const uint32_t *xy, uint32_t count, uint64_t tag)
{
    if (!g.ready || fwd() || !count || count > 4096)
        return false;
    uint32_t layer = 0;
    Tex *o = imageOf(name, layer);
    if (!o || !isDepth(o->fmt) || o->image == VK_NULL_HANDLE)
        return false;
    DepthGrid *d = nullptr;
    for (DepthGrid &c : g_depthGrid)
        if (!c.pending)
        {
            d = &c;
            break;
        }
    if (!d)
        return false;
    if (d->cap < count)
    {
        if (d->buf)
            later([b = d->buf, m = d->mem] { vkDestroyBuffer(g.dev, b, nullptr); vkFreeMemory(g.dev, m, nullptr); });
        d->buf = VK_NULL_HANDLE, d->mem = VK_NULL_HANDLE, d->map = nullptr, d->cap = 0;
        if (!makeBuffer(4096u * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT, d->buf, d->mem, &d->map))
            return false;
        d->cap = 4096;
    }
    endRendering("the cinema's depth grid");
    flushClears();
    barrier();
    std::vector<VkBufferImageCopy> regions(count);
    const int32_t ow = static_cast<int32_t>(o->w), oh = static_cast<int32_t>(o->h);
    for (uint32_t i = 0; i < count; ++i)
    {
        VkBufferImageCopy &c = regions[i];
        c = VkBufferImageCopy{};
        c.bufferOffset = static_cast<VkDeviceSize>(i) * 4u;
        c.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, layer, 1};
        const int32_t x = std::clamp(static_cast<int32_t>(xy[i * 2]), 0, ow - 1), y = std::clamp(static_cast<int32_t>(xy[i * 2 + 1]), 0, oh - 1);
        c.imageOffset = {x, o->flipY ? oh - 1 - y : y, 0};
        c.imageExtent = {1, 1, 1};
    }
    vkCmdCopyImageToBuffer(cmd(), o->image, VK_IMAGE_LAYOUT_GENERAL, d->buf, count, regions.data());
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    d->count = count, d->tag = tag, d->serial = g.serial, d->pending = true;
    return true;
}
bool depthGridDone(float *out, uint32_t maxCount, uint32_t &count, uint64_t &tag)
{
    DepthGrid *best = nullptr;
    for (DepthGrid &c : g_depthGrid)
        if (c.pending && submissionDone(c.serial) == 1)
        {
            if (!best || c.serial > best->serial)
            {
                if (best)
                    best->pending = false;
                best = &c;
            }
            else
                c.pending = false;
        }
    if (!best)
        return false;
    count = std::min(best->count, maxCount);
    std::memcpy(out, best->map, static_cast<size_t>(count) * 4u);
    tag = best->tag;
    best->pending = false;
    return true;
}
GLuint swapchainImage(uint64_t vkImage, uint32_t w, uint32_t h)
{
    const GLuint name = g_nextName++;
    Tex &t = g_tex[name];
    t.target = GL_TEXTURE_2D;
    t.internal = GL_RGBA8;
    t.w = w, t.h = h, t.layers = 1, t.levels = 1;
    t.fmt = VK_FORMAT_R8G8B8A8_UNORM; // (the image is sRGB, made mutable: the gamma-encoded pictures go in as they are)
    t.vkLevels = 1;
    t.image = reinterpret_cast<VkImage>(vkImage);
    t.foreign = true;
    t.flipY = true;
    t.rt = true;
    return name;
}

// GL's syncs as submissions: a fence is the work so far submitted, waiting on it waits for that submission.
GLsync FenceSync(GLenum condition, GLbitfield flags)
{
    if (fwd())
        return ::glFenceSync(condition, flags);
    if (g.recording)
        submit(false);
    return reinterpret_cast<GLsync>(static_cast<uintptr_t>(g.serial) + 1u);
}
GLenum ClientWaitSync(GLsync sync, GLbitfield flags, GLuint64 timeout)
{
    if (fwd())
        return ::glClientWaitSync(sync, flags, timeout);
    const uint64_t serial = reinterpret_cast<uintptr_t>(sync) - 1u;
    for (Slot &sl : g.slots)
        if (sl.submitted && sl.serial <= serial)
            retire(sl);
    return GL_CONDITION_SATISFIED;
}
void DeleteSync(GLsync sync)
{
    if (fwd())
        ::glDeleteSync(sync);
}
void Flush()
{
    if (fwd())
        ::glFlush();
    else if (g.ready)
        submit(false);
}
void Finish()
{
    if (fwd())
    {
        ::glFinish();
        return;
    }
    if (!g.ready)
        return;
    submit(false);
    for (Slot &sl : g.slots)
        retire(sl);
}
GLenum GetError() { return fwd() ? ::glGetError() : GL_NO_ERROR; }

// Timestamps: one query pool, a query per GL query name.
namespace
{
    VkQueryPool g_tsPool = VK_NULL_HANDLE;
    std::unordered_map<GLuint, uint32_t> g_tsIndex;
}
void GenQueries(GLsizei n, GLuint *q)
{
    if (fwd())
    {
        ::glGenQueries(n, q);
        return;
    }
    for (GLsizei i = 0; i < n; ++i)
    {
        q[i] = g_nextName++;
        const uint32_t at = static_cast<uint32_t>(g_tsIndex.size());
        g_tsIndex[q[i]] = at;
    }
}
void QueryCounter(GLuint q, GLenum target)
{
    if (fwd())
    {
        ::glQueryCounter(q, target);
        return;
    }
    if (!g.ready)
        return;
    if (!g_tsPool)
    {
        VkQueryPoolCreateInfo qp{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qp.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qp.queryCount = 64;
        vkCreateQueryPool(g.dev, &qp, nullptr, &g_tsPool);
    }
    auto it = g_tsIndex.find(q);
    if (it == g_tsIndex.end() || it->second >= 64)
        return;
    endRendering("a timestamp");
    VkCommandBuffer c = cmd();
    vkCmdResetQueryPool(c, g_tsPool, it->second, 1);
    vkCmdWriteTimestamp(c, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_tsPool, it->second);
}
void GetQueryObjectuiv(GLuint q, GLenum pname, GLuint *v)
{
    if (fwd())
    {
        ::glGetQueryObjectuiv(q, pname, v);
        return;
    }
    *v = 0;
    auto it = g_tsIndex.find(q);
    if (!g_tsPool || it == g_tsIndex.end())
        return;
    uint64_t t = 0;
    *v = vkGetQueryPoolResults(g.dev, g_tsPool, it->second, 1, sizeof t, &t, sizeof t, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS ? 1u : 0u;
}
void GetQueryObjectui64v(GLuint q, GLenum pname, GLuint64 *v)
{
    if (fwd())
    {
        ::glGetQueryObjectui64v(q, pname, v);
        return;
    }
    *v = 0;
    auto it = g_tsIndex.find(q);
    if (!g_tsPool || it == g_tsIndex.end())
        return;
    uint64_t t = 0;
    if (vkGetQueryPoolResults(g.dev, g_tsPool, it->second, 1, sizeof t, &t, sizeof t, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
        *v = static_cast<GLuint64>(static_cast<double>(t) * g.props.limits.timestampPeriod);
}
void *MapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access)
{
    if (fwd())
        return ::glMapBufferRange(target, offset, length, access);
    Buf *b = bufBound(target);
    return b && b->map ? b->map + offset : nullptr;
}
// A read back of one layer of an image, rows as GL has them (from the bottom).
static void readImage(GLuint name, GLint x, GLint y, GLsizei w, GLsizei h, void *data)
{
    uint32_t layer = 0;
    Tex *t = texOf(name);
    Tex *o = imageOf(name, layer);
    if (!t || !o || isDepth(o->fmt) || w <= 0 || h <= 0)
        return;
    endRendering("a read-back");
    flushClears();
    barrier();
    const size_t row = static_cast<size_t>(w) * 4u;
    VkBuffer sb = VK_NULL_HANDLE;
    VkDeviceSize off = 0;
    uint8_t *p = stage(row * h, sb, off);
    if (!p)
        return;
    VkBufferImageCopy c{};
    c.bufferOffset = off;
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1};
    c.imageOffset = {x, o->flipY ? static_cast<int32_t>(o->h) - y - h : y, 0};
    c.imageExtent = {static_cast<uint32_t>(w), static_cast<uint32_t>(h), 1};
    vkCmdCopyImageToBuffer(cmd(), o->image, VK_IMAGE_LAYOUT_GENERAL, sb, 1, &c);
    submit(true);
    for (GLsizei r = 0; r < h; ++r)
        std::memcpy(static_cast<uint8_t *>(data) + row * r, p + row * (o->flipY ? h - 1 - r : r), row);
}
void ReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, void *data)
{
    if (fwd())
    {
        ::glReadPixels(x, y, w, h, format, type, data);
        return;
    }
    if (format == GL_RGBA && type == GL_UNSIGNED_BYTE)
        readImage(g_fbo[g_curFbo].color, x, y, w, h, data);
}
void GetTexImage(GLenum target, GLint level, GLenum format, GLenum type, void *data)
{
    if (fwd())
    {
        ::glGetTexImage(target, level, format, type, data);
        return;
    }
    if (target != GL_TEXTURE_2D || format != GL_RGBA || type != GL_UNSIGNED_BYTE || level)
        return;
    const GLuint name = g_unit < 16 ? g_bound[g_unit][0] : 0;
    if (Tex *t = texOf(name))
    {
        uint32_t l = 0;
        if (Tex *o = imageOf(name, l))
            readImage(name, 0, 0, static_cast<GLsizei>(o->w), static_cast<GLsizei>(o->h), data);
        (void)t;
    }
}
void PixelStorei(GLenum pname, GLint v)
{
    if (fwd())
        ::glPixelStorei(pname, v);
}
GLenum CheckFramebufferStatus(GLenum target) { return fwd() ? ::glCheckFramebufferStatus(target) : GL_FRAMEBUFFER_COMPLETE; }
void GetShaderiv(GLuint sh, GLenum pname, GLint *v)
{
    if (fwd())
        ::glGetShaderiv(sh, pname, v);
    else
        *v = pname == GL_COMPILE_STATUS ? GL_TRUE : 0;
}
void GetProgramiv(GLuint pr, GLenum pname, GLint *v)
{
    if (fwd())
    {
        ::glGetProgramiv(pr, pname, v);
        return;
    }
    // (linked when it built on Vulkan)
    auto it = g_prog.find(pr);
    *v = pname == GL_LINK_STATUS ? ((it != g_prog.end() && it->second.vk > 0) ? GL_TRUE : GL_FALSE) : 0;
}
void CompileShader(GLuint sh)
{
    if (fwd())
        ::glCompileShader(sh);
}
void GenVertexArrays(GLsizei n, GLuint *a)
{
    if (fwd())
    {
        ::glGenVertexArrays(n, a);
        return;
    }
    for (GLsizei i = 0; i < n; ++i)
        a[i] = g_nextName++;
}
void GetIntegerv(GLenum pname, GLint *v)
{
    if (!fwd() && pname == GL_CURRENT_PROGRAM)
        *v = static_cast<GLint>(g_curProgram);
    else
        ::glGetIntegerv(pname, v);
}
}

#endif
