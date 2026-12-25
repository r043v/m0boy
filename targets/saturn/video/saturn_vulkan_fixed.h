/* The compositor compiled for the settings a game uses, inside saturn_vulkan.c.
 *
 * vdp2.comp asks the registers what to draw at each dot, and the answers are those of the whole picture: which backgrounds,
 * their formats, their order, the windows.  A game has a few such settings and keeps each for long.  When one has lasted
 * FIXED_PATIENCE pictures, a thread compiles vdp2.comp with these registers as constants (-DFIXED); until it is there
 * the general shader draws.  A register that changes down the picture is still read on each line.  Both give the same dots.
 *
 * SATURN_FIXED=0: the general shader only.  SATURN_FIXED=now: compile at once and wait for it (tests). */

#ifdef SATURN_VULKAN_VDP1_TYPES

static const uint16_t fixed_registers[] = {   /* K000 and the others of vdp2.comp, in this order */
    0x000, 0x00e, 0x010, 0x012, 0x014, 0x016, 0x018, 0x01a, 0x01c, 0x01e, 0x020, 0x022, 0x024, 0x026, 0x028,
    0x02a, 0x02c, 0x02e, 0x030, 0x032, 0x034, 0x036, 0x038, 0x03a, 0x03c, 0x03e, 0x09a, 0x0b0, 0x0b4, 0x0b6,
    0x0d0, 0x0d2, 0x0d4, 0x0d6, 0x0e0, 0x0e2, 0x0e4, 0x0e6, 0x0e8, 0x0ea, 0x0ec, 0x0ee, 0x0f8, 0x0fa, 0x0fc,
    0x110, 0x112
};
enum { FIXED_REGISTERS = sizeof fixed_registers / sizeof *fixed_registers, FIXED_KEY = FIXED_REGISTERS + 2, FIXED_MOST = 256, FIXED_PATIENCE = 8 };
#define FIXED_VARIES 0xffffffffu
enum { FIXED_NEW, FIXED_ASKED, FIXED_READY, FIXED_FAILED };
typedef struct {
    int on, now, running, stop;
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t asked;
    unsigned count, last;
    struct {
        uint32_t key[FIXED_KEY];                /* the registers, the scale, which picture of the sprites */
        unsigned seen, drawn;                   /* pictures: asked before it was there, drawn with it */
        atomic_int state;
        VkPipeline pipeline;
    } of[FIXED_MOST];
    uint64_t drawn, general, varied, build_ns;   /* DEEPEEL_SAT_VAUDIT */
} Fixed;

#else

static int fixed_build(SaturnVulkan *v, unsigned n)
{
    const uint32_t *key = v->fixed.of[n].key, scale = key[FIXED_REGISTERS];
    const int raster = key[FIXED_REGISTERS + 1] != 0;
    uint32_t values[4 + FIXED_REGISTERS] = { scale, scale ? v->margin : 0, (scale > 1) & v->filter, scale ? v->back : 0 };
    VkSpecializationMapEntry entries[4 + FIXED_REGISTERS];
    if (!scale) values[0] = 1;                  /* the machine's own picture */
    memcpy(values + 4, key, sizeof *key * FIXED_REGISTERS);
    for (uint32_t i = 0; i < 4 + FIXED_REGISTERS; i++) entries[i] = (VkSpecializationMapEntry){ i < 4 ? i : i + 6, i * 4, 4 };
    const VkSpecializationInfo constants = { 4 + FIXED_REGISTERS, entries, sizeof values, values };
    const VkShaderModuleCreateInfo shader = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = raster ? sizeof saturn_vdp2_raster_fixed_spirv : sizeof saturn_vdp2_fixed_spirv,
        .pCode = raster ? saturn_vdp2_raster_fixed_spirv : saturn_vdp2_fixed_spirv,
    };
    VkShaderModule module;
    if (vkCreateShaderModule(v->device, &shader, NULL, &module) != VK_SUCCESS) return 0;
    const VkComputePipelineCreateInfo pipeline = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = v->layout,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main", .pSpecializationInfo = &constants,
        },
    };
    const uint64_t start = render_mono_ns();
    const VkResult result = vkCreateComputePipelines(v->device, VK_NULL_HANDLE, 1, &pipeline, NULL, &v->fixed.of[n].pipeline);
    v->fixed.build_ns += render_mono_ns() - start;
    vkDestroyShaderModule(v->device, module, NULL);
    return result == VK_SUCCESS;
}

static void *fixed_worker(void *arg)
{
    SaturnVulkan *v = arg;
    Fixed *f = &v->fixed;
    pthread_mutex_lock(&f->lock);
    while (!f->stop) {
        unsigned n = 0;
        while (n < f->count && atomic_load(&f->of[n].state) != FIXED_ASKED) n++;
        if (n == f->count) { pthread_cond_wait(&f->asked, &f->lock); continue; }
        pthread_mutex_unlock(&f->lock);
        atomic_store(&f->of[n].state, fixed_build(v, n) ? FIXED_READY : FIXED_FAILED);
        pthread_mutex_lock(&f->lock);
    }
    pthread_mutex_unlock(&f->lock);
    return NULL;
}

static void fixed_open(SaturnVulkan *v)
{
    Fixed *f = &v->fixed;
    const char *text = getenv("SATURN_FIXED");
    pthread_mutex_init(&f->lock, NULL);
    pthread_cond_init(&f->asked, NULL);
    f->on = !text || strcmp(text, "0");
    f->now = text && !strcmp(text, "now");
    if (f->on && !f->now) f->on = f->running = !pthread_create(&f->thread, NULL, fixed_worker, v);
}

static void fixed_close(SaturnVulkan *v)
{
    Fixed *f = &v->fixed;
    if (f->running) {
        pthread_mutex_lock(&f->lock);
        f->stop = 1;
        pthread_cond_signal(&f->asked);
        pthread_mutex_unlock(&f->lock);
        pthread_join(f->thread, NULL);
        f->running = 0;
    }
    if (getenv("DEEPEEL_SAT_VAUDIT") && f->on)
        fprintf(stderr, "audit vulkan fixed: settings=%u build=%.1fms pictures: fixed=%llu general=%llu varied=%llu\n", f->count, f->build_ns / 1e6,
                (unsigned long long)f->drawn, (unsigned long long)f->general, (unsigned long long)f->varied);
    for (unsigned n = 0; getenv("DEEPEEL_SAT_VAUDIT") && n < f->count; n++) {
        fprintf(stderr, "audit vulkan fixed: setting %u x%u pictures=%u:", n, f->of[n].key[FIXED_REGISTERS], f->of[n].drawn);
        for (unsigned i = 0; i < FIXED_REGISTERS; i++)
            if (f->of[n].key[i] == FIXED_VARIES) fprintf(stderr, " %03x=varies", fixed_registers[i]);
            else if (f->of[n].key[i]) fprintf(stderr, " %03x=%04x", fixed_registers[i], f->of[n].key[i]);
        fputc('\n', stderr);
    }
    if (!v->device) return;
    vkDeviceWaitIdle(v->device);
    for (unsigned n = 0; n < f->count; n++) vkDestroyPipeline(v->device, f->of[n].pipeline, NULL);
}

/* The registers as the GPU has them, `lines` of them that are `stride` words apart.  Returns how many of them change on the way:
 * the shader reads those. */
static unsigned fixed_key(const uint8_t *regs, unsigned lines, unsigned stride, uint32_t key[FIXED_KEY])
{
    unsigned varied = 0;
    for (unsigned i = 0; i < FIXED_REGISTERS; i++) {
        const uint8_t *at = regs + fixed_registers[i];
        key[i] = (uint32_t)at[0] << 8 | at[1];
        for (unsigned line = 1; stride && line < lines; line++)
            if (memcmp(at, at + line * stride * 4, 2)) { key[i] = FIXED_VARIES; varied++; break; }
    }
    return varied;
}

/* The pipeline of a picture with `key` at `scale` (0: the machine's own), or the general one. */
static VkPipeline fixed_pipeline(SaturnVulkan *v, uint32_t key[FIXED_KEY], unsigned varied, unsigned scale, VkPipeline general)
{
    Fixed *f = &v->fixed;
    if (!f->on) return general;
    f->varied += varied != 0;
    key[FIXED_REGISTERS] = scale;
    key[FIXED_REGISTERS + 1] = scale && v->raster.on;
    unsigned n = f->last;
    if (n >= f->count || memcmp(f->of[n].key, key, sizeof f->of[n].key))
        for (n = 0; n < f->count && memcmp(f->of[n].key, key, sizeof f->of[n].key); n++) {}
    if (n == FIXED_MOST) { f->general++; return general; }
    if (n == f->count) {
        memcpy(f->of[n].key, key, sizeof f->of[n].key);
        pthread_mutex_lock(&f->lock);
        f->count++;
        pthread_mutex_unlock(&f->lock);
    }
    f->last = n;
    if (atomic_load(&f->of[n].state) == FIXED_NEW && (f->now || ++f->of[n].seen >= FIXED_PATIENCE)) {
        if (f->now) atomic_store(&f->of[n].state, fixed_build(v, n) ? FIXED_READY : FIXED_FAILED);
        else {
            pthread_mutex_lock(&f->lock);
            atomic_store(&f->of[n].state, FIXED_ASKED);
            pthread_cond_signal(&f->asked);
            pthread_mutex_unlock(&f->lock);
        }
    }
    if (atomic_load(&f->of[n].state) != FIXED_READY) { f->general++; return general; }
    f->drawn++;
    f->of[n].drawn++;
    return f->of[n].pipeline;
}

#endif
