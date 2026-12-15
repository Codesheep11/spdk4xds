/* SPDX-License-Identifier: BSD-3-Clause
 * Diagnostic-only synchronous CPU scopes. Compiles out of normal builds.
 * Random sampling avoids aliasing with aggregate/window boundaries. Snapshot
 * messages execute on the owning SPDK thread, after I/O callbacks unwind.
 */
#ifndef XDS_NVME_COALESCE_CPU_H
#define XDS_NVME_COALESCE_CPU_H
#ifdef XDS_COALESCE_CPU_PROFILE
#include <stdatomic.h>
#include <x86intrin.h>

enum xds_cpu_phase { XDS_CPU_QUEUE, XDS_CPU_FLUSH, XDS_CPU_DRIVER,
	XDS_CPU_FANOUT, XDS_CPU_COMPLETE, XDS_CPU_PHASES };
struct xds_cpu_count { uint64_t calls, samples, ticks, segments, rng; };
struct xds_cpu_core {
	struct spdk_thread *thread;
	uint64_t timer_ticks, mask;
	bool enabled;
	struct xds_cpu_count count[XDS_CPU_PHASES];
};
struct xds_cpu_scope {
	struct xds_cpu_count *count;
	uint64_t start, ticks, segments;
	bool running;
};
static struct xds_cpu_core g_xds_cpu_cores[1024];
static __thread struct xds_cpu_core *g_xds_cpu_core;
static __thread struct xds_cpu_scope *g_xds_cpu_queue, *g_xds_cpu_flush, *g_xds_cpu_fanout;

static inline uint64_t
xds_cpu_start(void)
{
	_mm_lfence();
	return __rdtsc();
}
static inline uint64_t
xds_cpu_stop(void)
{
	unsigned aux;
	uint64_t value = __rdtscp(&aux);
	_mm_lfence();
	return value;
}
static void
xds_cpu_init(void)
{
	const char *value = getenv("XDS_COALESCE_CPU_SHIFT");
	char *end;
	unsigned long shift;
	uint32_t core = spdk_env_get_current_core();
	if (!value || core >= SPDK_COUNTOF(g_xds_cpu_cores) || g_xds_cpu_core)
		return;
	errno = 0;
	shift = strtoul(value, &end, 10);
	if (errno || end == value || *end || value[0] == '-' || shift > 20)
		return;
	g_xds_cpu_core = &g_xds_cpu_cores[core];
	g_xds_cpu_core->thread = spdk_get_thread();
	g_xds_cpu_core->mask = (UINT64_C(1) << shift) - 1;
	g_xds_cpu_core->timer_ticks = UINT64_MAX;
	for (unsigned i = 0; i < 4096; i++) {
		uint64_t start = xds_cpu_start(), elapsed = xds_cpu_stop() - start;
		g_xds_cpu_core->timer_ticks = spdk_min(g_xds_cpu_core->timer_ticks, elapsed);
	}
	for (unsigned i = 0; i < XDS_CPU_PHASES; i++)
		g_xds_cpu_core->count[i].rng = UINT64_C(0x9384ace158445331) ^ ((uint64_t)core << 32) ^ i;
	g_xds_cpu_core->enabled = true;
}
static inline void
xds_cpu_begin(struct xds_cpu_scope *s, enum xds_cpu_phase phase)
{
	memset(s, 0, sizeof(*s));
	if (!g_xds_cpu_core || !g_xds_cpu_core->enabled)
		return;
	struct xds_cpu_count *c = &g_xds_cpu_core->count[phase];
	c->calls++;
	c->rng = c->rng * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
	if (((c->rng >> 32) & g_xds_cpu_core->mask) != 0)
		return;
	s->count = c;
	s->running = true;
	s->start = xds_cpu_start();
}
static inline void
xds_cpu_pause(struct xds_cpu_scope *s)
{
	if (s && s->running) {
		s->ticks += xds_cpu_stop() - s->start;
		s->segments++;
		s->running = false;
	}
}
static inline void
xds_cpu_resume(struct xds_cpu_scope *s)
{
	if (s && s->count && !s->running) {
		s->start = xds_cpu_start();
		s->running = true;
	}
}
static inline void
xds_cpu_end(struct xds_cpu_scope *s)
{
	xds_cpu_pause(s);
	if (s->count) {
		s->count->samples++;
		s->count->ticks += s->ticks;
		s->count->segments += s->segments;
	}
}
struct xds_cpu_snapshot {
	struct xds_cpu_core *source;
	struct xds_cpu_core copy;
	atomic_bool done;
};
static void
xds_cpu_snapshot_msg(void *arg)
{
	struct xds_cpu_snapshot *s = arg;
	s->copy = *s->source;
	atomic_store_explicit(&s->done, true, memory_order_release);
}
/* Private diagnostic library export; not part of the production SPDK ABI. */
int xds_nvme_coalesce_cpu_snapshot(unsigned round, const char *phase);
int
xds_nvme_coalesce_cpu_snapshot(unsigned round, const char *phase)
{
	static const char *names[] = {"queue", "flush", "driver", "fanout", "complete"};
	for (unsigned core = 0; core < SPDK_COUNTOF(g_xds_cpu_cores); core++) {
		if (!g_xds_cpu_cores[core].enabled)
			continue;
		struct xds_cpu_snapshot s = {.source = &g_xds_cpu_cores[core]};
		atomic_init(&s.done, false);
		int rc = spdk_thread_send_msg(s.source->thread, xds_cpu_snapshot_msg, &s);
		if (rc)
			return rc;
		while (!atomic_load_explicit(&s.done, memory_order_acquire))
			spdk_pause();
		for (unsigned i = 0; i < XDS_CPU_PHASES; i++) {
			struct xds_cpu_count *c = &s.copy.count[i];
			printf("XDS_COALESCE_CPU round=%u phase=%s core=%u category=%s calls=%" PRIu64
			       " samples=%" PRIu64 " ticks=%" PRIu64 " segments=%" PRIu64
			       " timer_ticks=%" PRIu64 " tick_rate=%" PRIu64 "\n", round, phase, core,
			       names[i], c->calls, c->samples, c->ticks, c->segments, s.copy.timer_ticks,
			       spdk_get_ticks_hz());
		}
	}
	fflush(stdout);
	return 0;
}
#define XDS_CPU_IMPL(name) name##_cpu_impl
#else
#define XDS_CPU_IMPL(name) name
#endif
#endif
