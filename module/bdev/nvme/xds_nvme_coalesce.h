/* SPDX-License-Identifier: BSD-3-Clause
 * Included by bdev_nvme.c after its normal submission helpers. Thread-local,
 * bounded tail merging after RAID mapping. No allocation on the I/O path.
 */
#define XDS_MERGE_MEMBERS 64
#define XDS_MERGE_IOVS 256
#define XDS_MERGE_POOL 64

struct xds_nvme_merge {
	struct xds_nvme_merge *next;
	struct xds_nvme_coalescer *owner;
	struct nvme_bdev_io *members[XDS_MERGE_MEMBERS];
	/* Borrow immutable iovec arrays until their original I/O completes. */
	struct { const struct iovec *iovs; uint32_t count; } views[XDS_MERGE_MEMBERS];
	uint64_t lba, blocks, max_blocks;
	uint32_t count, iovcnt, max_iovs, member, pos, offset;
	bool write;
};

struct xds_nvme_coalescer {
	struct xds_nvme_merge pool[XDS_MERGE_POOL];
	struct xds_nvme_merge *free, *pending;
	struct spdk_poller *poller;
	uint64_t max_bytes;
	uint64_t members, commands, joined, fallback, input_iovs, output_iovs;
};

static void bdev_nvme_readv_done(void *ref, const struct spdk_nvme_cpl *cpl);
static void bdev_nvme_writev_done(void *ref, const struct spdk_nvme_cpl *cpl);

static void
xds_merge_reset_sgl(void *arg, uint32_t offset)
{
	struct xds_nvme_merge *m = arg;
	m->member = m->pos = 0;
	while (m->member < m->count) {
		const struct iovec *iov = m->views[m->member].iovs;
		uint32_t count = m->views[m->member].count;
		while (m->pos < count && offset >= iov[m->pos].iov_len)
			offset -= iov[m->pos++].iov_len;
		if (m->pos < count)
			break;
		m->member++;
		m->pos = 0;
	}
	m->offset = offset;
}

static int
xds_merge_next_sge(void *arg, void **address, uint32_t *length)
{
	struct xds_nvme_merge *m = arg;
	if (m->member == m->count)
		return -EINVAL;
	const struct iovec *iov = &m->views[m->member].iovs[m->pos];
	*address = (char *)iov->iov_base + m->offset;
	*length = iov->iov_len - m->offset;
	m->offset = 0;
	if (++m->pos == m->views[m->member].count) {
		m->member++;
		m->pos = 0;
	}
	return 0;
}

static void
xds_merge_release(struct xds_nvme_merge *m)
{
	m->next = m->owner->free;
	m->owner->free = m;
}

static void
XDS_CPU_IMPL(xds_merge_done)(void *arg, const struct spdk_nvme_cpl *cpl)
{
	struct xds_nvme_merge *m = arg;
	struct nvme_bdev_io *members[XDS_MERGE_MEMBERS];
	uint32_t count = m->count;
	bool write = m->write;
	memcpy(members, m->members, count * sizeof(*members));
	/* Release before callbacks, which may resubmit or drop the last channel ref. */
	for (uint32_t i = 0; i < count; i++)
		members[i]->xds_merge = NULL;
	xds_merge_release(m);
	for (uint32_t i = 0; i < count; i++) {
		if (write)
			bdev_nvme_writev_done(members[i], cpl);
		else
			bdev_nvme_readv_done(members[i], cpl);
	}
}

#ifdef XDS_COALESCE_CPU_PROFILE
static void
xds_merge_done(void *arg, const struct spdk_nvme_cpl *cpl)
{
	struct xds_nvme_merge *m = arg;
	if (m->write) { xds_merge_done_cpu_impl(arg, cpl); return; }
	struct xds_cpu_scope scope;
	struct xds_cpu_scope *previous = g_xds_cpu_fanout;
	xds_cpu_begin(&scope, XDS_CPU_FANOUT);
	g_xds_cpu_fanout = &scope;
	xds_merge_done_cpu_impl(arg, cpl);
	g_xds_cpu_fanout = previous;
	xds_cpu_end(&scope);
}
#endif

static void
XDS_CPU_IMPL(xds_nvme_coalesce_flush)(struct nvme_bdev_channel *ch)
{
	struct xds_nvme_coalescer *c = ch->xds_coalescer;
	struct xds_nvme_merge *m;
	struct nvme_bdev_io *first;
	int rc;
	if (!c || !(m = c->pending))
		return;
	c->pending = NULL;
	first = m->members[0];
	/* A singleton never copies descriptors or changes the normal I/O path. */
	if (m->count == 1) {
		first->xds_merge = NULL;
		xds_merge_release(m);
		if (nvme_io_path_is_available(first->io_path))
			_bdev_nvme_submit_request(ch, spdk_bdev_io_from_ctx(first));
		else
			bdev_nvme_io_complete(first, -ENXIO);
		return;
	}
	if (!nvme_io_path_is_available(first->io_path)) {
		struct nvme_bdev_io *members[XDS_MERGE_MEMBERS];
		uint32_t count = m->count;
		memcpy(members, m->members, count * sizeof(*members));
		for (uint32_t i = 0; i < count; i++)
			members[i]->xds_merge = NULL;
		xds_merge_release(m);
		for (uint32_t i = 0; i < count; i++)
			bdev_nvme_io_complete(members[i], -ENXIO);
		return;
	}
	if (m->write)
		rc = spdk_nvme_ns_cmd_writev_with_md(first->io_path->nvme_ns->ns,
			first->io_path->qpair->qpair, m->lba, m->blocks,
			xds_merge_done, m, 0, xds_merge_reset_sgl, xds_merge_next_sge, NULL, 0, 0);
	else {
#ifdef XDS_COALESCE_CPU_PROFILE
	struct xds_cpu_scope driver;
	struct xds_cpu_scope *parent = g_xds_cpu_flush;
	xds_cpu_pause(parent);
	xds_cpu_begin(&driver, XDS_CPU_DRIVER);
#endif
		rc = spdk_nvme_ns_cmd_readv_with_md(first->io_path->nvme_ns->ns,
			first->io_path->qpair->qpair, m->lba, m->blocks,
			xds_merge_done, m, 0, xds_merge_reset_sgl, xds_merge_next_sge, NULL, 0, 0);
#ifdef XDS_COALESCE_CPU_PROFILE
	xds_cpu_end(&driver);
	xds_cpu_resume(parent);
#endif
	}
	if (rc == 0) {
		c->commands++;
		c->joined += m->count - 1;
		c->output_iovs += m->iovcnt;
		uint64_t now = 0;
		for (uint32_t i = 0; i < m->count; i++) {
			if (m->members[i]->xds_stage_sample) {
				if (!now)
					now = spdk_get_ticks();
				m->members[i]->xds_stage_sample->cmd_submit_done_tsc = now;
			}
		}
		return;
	}
	/* Nothing was accepted. NOMEM/failover retries retain the original IDs. */
	struct nvme_bdev_io *members[XDS_MERGE_MEMBERS];
	uint32_t count = m->count;
	memcpy(members, m->members, count * sizeof(*members));
	for (uint32_t i = 0; i < count; i++)
		members[i]->xds_merge = NULL;
	xds_merge_release(m);
	for (uint32_t i = 0; i < count; i++)
		bdev_nvme_io_complete(members[i], rc);
}

#ifdef XDS_COALESCE_CPU_PROFILE
static void
xds_nvme_coalesce_flush(struct nvme_bdev_channel *ch)
{
	struct xds_cpu_scope *queue = g_xds_cpu_queue;
	xds_cpu_pause(queue);
	if (!ch->xds_coalescer || !ch->xds_coalescer->pending || ch->xds_coalescer->pending->write) {
		xds_nvme_coalesce_flush_cpu_impl(ch);
	} else {
		struct xds_cpu_scope scope;
		struct xds_cpu_scope *previous = g_xds_cpu_flush;
		xds_cpu_begin(&scope, XDS_CPU_FLUSH);
		g_xds_cpu_flush = &scope;
		xds_nvme_coalesce_flush_cpu_impl(ch);
		g_xds_cpu_flush = previous;
		xds_cpu_end(&scope);
	}
	xds_cpu_resume(queue);
}
#endif

static int
xds_nvme_coalesce_poll(void *arg)
{
	struct nvme_bdev_channel *ch = arg;
	bool busy = ch->xds_coalescer->pending != NULL;
	xds_nvme_coalesce_flush(ch);
	return busy ? SPDK_POLLER_BUSY : SPDK_POLLER_IDLE;
}

static void
xds_nvme_coalesce_init(struct nvme_bdev_channel *ch)
{
#ifdef XDS_COALESCE_CPU_PROFILE
	xds_cpu_init();
#endif
	const char *value = getenv("XDS_LBA_COALESCE");
	struct xds_nvme_coalescer *c;
	if (!value || strcmp(value, "1") != 0)
		return;
	c = calloc(1, sizeof(*c));
	if (!c)
		return;
	value = getenv("XDS_LBA_COALESCE_MAX_BYTES");
	if (value && *value) {
		char *end;
		errno = 0;
		c->max_bytes = strtoull(value, &end, 10);
		if (errno || value[0] == '-' || *end || c->max_bytes % 4096) {
			SPDK_ERRLOG("Invalid XDS_LBA_COALESCE_MAX_BYTES='%s'; coalescing disabled\n", value);
			free(c);
			return;
		}
	}
	for (unsigned i = 0; i < XDS_MERGE_POOL; i++) {
		c->pool[i].owner = c;
		c->pool[i].next = c->free;
		c->free = &c->pool[i];
	}
	c->poller = SPDK_POLLER_REGISTER(xds_nvme_coalesce_poll, ch, 0);
	if (!c->poller) {
		free(c);
		return;
	}
	ch->xds_coalescer = c;
}

static void
xds_nvme_coalesce_fini(struct nvme_bdev_channel *ch)
{
	struct xds_nvme_coalescer *c = ch->xds_coalescer;
	if (!c)
		return;
	/* Channel destruction is deferred until all bdev I/O has completed. */
	assert(c->pending == NULL);
	spdk_poller_unregister(&c->poller);
	SPDK_NOTICELOG("XDS_COALESCE members=%" PRIu64 " aggregate_commands=%" PRIu64
		" joined=%" PRIu64 " fallback=%" PRIu64 " input_iovs=%" PRIu64
		" aggregate_iovs=%" PRIu64 "\n", c->members, c->commands,
		c->joined, c->fallback, c->input_iovs, c->output_iovs);
	ch->xds_coalescer = NULL;
	free(c);
}

static bool
XDS_CPU_IMPL(xds_nvme_coalesce_queue)(struct nvme_bdev_channel *ch, struct spdk_bdev_io *io)
{
	struct xds_nvme_coalescer *c = ch->xds_coalescer;
	struct nvme_bdev_io *bio = (void *)io->driver_ctx;
	struct xds_nvme_merge *m;
	struct spdk_nvme_ns *ns;
	uint64_t max_blocks;
	uint32_t max_iovs, boundary;
	if (!c || bio->retry_count ||
	    (io->type != SPDK_BDEV_IO_TYPE_READ && io->type != SPDK_BDEV_IO_TYPE_WRITE) ||
	    !io->u.bdev.iovs || io->u.bdev.iovcnt <= 0 ||
	    !io->u.bdev.iovs[0].iov_base || !io->u.bdev.num_blocks ||
	    io->bdev->md_len || io->u.bdev.md_buf || io->u.bdev.dif_check_flags ||
	    io->u.bdev.memory_domain || io->u.bdev.accel_sequence ||
	    io->u.bdev.nvme_cdw12.raw || io->u.bdev.nvme_cdw13.raw)
		return false;
	ns = bio->io_path->nvme_ns->ns;
	if (spdk_nvme_ns_get_csi(ns) != SPDK_NVME_CSI_NVM)
		return false;
	max_blocks = spdk_nvme_ns_get_max_io_xfer_size(ns) / io->bdev->blocklen;
	max_blocks = spdk_min(max_blocks, UINT16_MAX + 1u);
	if (c->max_bytes)
		max_blocks = spdk_min(max_blocks, c->max_bytes / io->bdev->blocklen);
	max_iovs = spdk_min(spdk_nvme_ctrlr_get_max_sges(
		bio->io_path->qpair->ctrlr->ctrlr), XDS_MERGE_IOVS);
	boundary = io->bdev->split_on_optimal_io_boundary ? io->bdev->optimal_io_boundary : 0;
	if (io->u.bdev.num_blocks > max_blocks || (uint32_t)io->u.bdev.iovcnt > max_iovs)
		return false;
	/* DMA translation still happens in the driver, including physical SGL
	 * compaction. Preserve caller iovecs here, including registration edges. */
	for (int i = 0; i < io->u.bdev.iovcnt; i++)
		if (!io->u.bdev.iovs[i].iov_base || !io->u.bdev.iovs[i].iov_len ||
		    io->u.bdev.iovs[i].iov_len > UINT32_MAX)
			return false;
	m = c->pending;
	if (m && (m->members[0]->io_path != bio->io_path ||
	    m->write != (io->type == SPDK_BDEV_IO_TYPE_WRITE) ||
	    m->lba + m->blocks != io->u.bdev.offset_blocks ||
	    m->blocks + io->u.bdev.num_blocks > m->max_blocks ||
	    m->count == XDS_MERGE_MEMBERS ||
	    m->iovcnt + io->u.bdev.iovcnt > m->max_iovs ||
	    (boundary && m->lba / boundary !=
	     (io->u.bdev.offset_blocks + io->u.bdev.num_blocks - 1) / boundary))) {
		xds_nvme_coalesce_flush(ch);
		m = NULL;
	}
	if (!m) {
		if (!(m = c->free)) {
			c->fallback++;
			return false;
		}
		c->free = m->next;
		m->count = m->iovcnt = m->member = m->pos = m->offset = 0;
		m->blocks = 0;
		m->lba = io->u.bdev.offset_blocks;
		m->max_blocks = max_blocks;
		m->max_iovs = max_iovs;
		m->write = io->type == SPDK_BDEV_IO_TYPE_WRITE;
		c->pending = m;
	}
	/* Original bdev I/O retains its descriptors through completion. Keep a
	 * view per member instead of copying/scanning another flat iovec array. */
	m->views[m->count].iovs = io->u.bdev.iovs;
	m->views[m->count].count = io->u.bdev.iovcnt;
	m->members[m->count++] = bio;
	bio->xds_merge = m;
	m->iovcnt += io->u.bdev.iovcnt;
	m->blocks += io->u.bdev.num_blocks;
	c->members++;
	c->input_iovs += io->u.bdev.iovcnt;
	if (m->blocks == m->max_blocks || m->count == XDS_MERGE_MEMBERS ||
	    m->iovcnt == m->max_iovs)
		xds_nvme_coalesce_flush(ch);
	return true;
}

#ifdef XDS_COALESCE_CPU_PROFILE
static bool
xds_nvme_coalesce_queue(struct nvme_bdev_channel *ch, struct spdk_bdev_io *io)
{
	if (io->type != SPDK_BDEV_IO_TYPE_READ)
		return xds_nvme_coalesce_queue_cpu_impl(ch, io);
	struct xds_cpu_scope scope;
	struct xds_cpu_scope *previous = g_xds_cpu_queue;
	xds_cpu_begin(&scope, XDS_CPU_QUEUE);
	g_xds_cpu_queue = &scope;
	bool accepted = xds_nvme_coalesce_queue_cpu_impl(ch, io);
	g_xds_cpu_queue = previous;
	xds_cpu_end(&scope);
	return accepted;
}
#endif
