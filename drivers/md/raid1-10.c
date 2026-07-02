// SPDX-License-Identifier: GPL-2.0
/* Maximum size of each resync request */
#define RESYNC_BLOCK_SIZE (64*1024)
#define RESYNC_PAGES ((RESYNC_BLOCK_SIZE + PAGE_SIZE-1) / PAGE_SIZE)

/* when we get a read error on a read-only array, we redirect to another
 * device without failing the first device, or trying to over-write to
 * correct the read error.  To keep track of bad blocks on a per-bio
 * level, we store IO_BLOCKED in the appropriate 'bios' pointer
 */
#define IO_BLOCKED ((struct bio *)1)
/* When we successfully write to a known bad-block, we need to remove the
 * bad-block marking which must be done from process context.  So we record
 * the success by setting devs[n].bio to IO_MADE_GOOD
 */
#define IO_MADE_GOOD ((struct bio *)2)

#define BIO_SPECIAL(bio) ((unsigned long)bio <= 2)
#define MAX_PLUG_BIO 32

/*
 * Per-bucket I/O barrier constants, shared by RAID 1 and RAID 10.
 *
 * Each barrier unit covers 64 MB (BARRIER_UNIT_SECTOR_SIZE sectors).
 * The number of buckets is chosen so that four arrays of atomic_t
 * (nr_pending, nr_waiting, nr_queued, barrier) each fit in one page.
 */
#define BARRIER_UNIT_SECTOR_BITS	17
#define BARRIER_UNIT_SECTOR_SIZE	(1 << BARRIER_UNIT_SECTOR_BITS)
#define BARRIER_BUCKETS_NR_BITS		(PAGE_SHIFT - ilog2(sizeof(atomic_t)))
#define BARRIER_BUCKETS_NR		(1 << BARRIER_BUCKETS_NR_BITS)

static inline int sector_to_idx(sector_t sector)
{
	return hash_long(sector >> BARRIER_UNIT_SECTOR_BITS,
			 BARRIER_BUCKETS_NR_BITS);
}

static inline sector_t align_to_barrier_unit_end(sector_t start_sector,
						 sector_t sectors)
{
	sector_t len;

	WARN_ON(sectors == 0);
	/*
	 * len is the number of sectors from start_sector to end of the
	 * barrier unit which start_sector belongs to.
	 */
	len = round_up(start_sector + 1, BARRIER_UNIT_SECTOR_SIZE) -
	      start_sector;

	if (len > sectors)
		len = sectors;

	return len;
}

/* for managing resync I/O pages */
struct resync_pages {
	void		*raid_bio;
	struct page	*pages[RESYNC_PAGES];
};

struct raid1_plug_cb {
	struct blk_plug_cb	cb;
	struct bio_list		pending;
	unsigned int		count;
};

static void rbio_pool_free(void *rbio, void *data)
{
	kfree(rbio);
}

static inline int resync_alloc_pages(struct resync_pages *rp,
				     gfp_t gfp_flags)
{
	int i;

	for (i = 0; i < RESYNC_PAGES; i++) {
		rp->pages[i] = alloc_page(gfp_flags);
		if (!rp->pages[i])
			goto out_free;
	}

	return 0;

out_free:
	while (--i >= 0)
		put_page(rp->pages[i]);
	return -ENOMEM;
}

static inline void resync_free_pages(struct resync_pages *rp)
{
	int i;

	for (i = 0; i < RESYNC_PAGES; i++)
		put_page(rp->pages[i]);
}

static inline void resync_get_all_pages(struct resync_pages *rp)
{
	int i;

	for (i = 0; i < RESYNC_PAGES; i++)
		get_page(rp->pages[i]);
}

static inline struct page *resync_fetch_page(struct resync_pages *rp,
					     unsigned idx)
{
	if (WARN_ON_ONCE(idx >= RESYNC_PAGES))
		return NULL;
	return rp->pages[idx];
}

/*
 * 'strct resync_pages' stores actual pages used for doing the resync
 *  IO, and it is per-bio, so make .bi_private points to it.
 */
static inline struct resync_pages *get_resync_pages(struct bio *bio)
{
	return bio->bi_private;
}

/* generally called after bio_reset() for reseting bvec */
static void md_bio_reset_resync_pages(struct bio *bio, struct resync_pages *rp,
			       int size)
{
	int idx = 0;

	/* initialize bvec table again */
	do {
		struct page *page = resync_fetch_page(rp, idx);
		int len = min_t(int, size, PAGE_SIZE);

		if (WARN_ON(!bio_add_page(bio, page, len, 0))) {
			bio->bi_status = BLK_STS_RESOURCE;
			bio_endio(bio);
			return;
		}

		size -= len;
	} while (idx++ < RESYNC_PAGES && size > 0);
}


static inline void raid1_submit_write(struct bio *bio)
{
	struct md_rdev *rdev = (void *)bio->bi_bdev;

	bio->bi_next = NULL;
	bio_set_dev(bio, rdev->bdev);
	if (test_bit(Faulty, &rdev->flags))
		bio_io_error(bio);
	else if (unlikely(bio_op(bio) ==  REQ_OP_DISCARD &&
			  !bdev_max_discard_sectors(bio->bi_bdev)))
		/* Just ignore it */
		bio_endio(bio);
	else
		submit_bio_noacct(bio);
}

static inline bool raid1_add_bio_to_plug(struct mddev *mddev, struct bio *bio,
				      blk_plug_cb_fn unplug, int copies)
{
	struct raid1_plug_cb *plug = NULL;
	struct blk_plug_cb *cb;

	/*
	 * If bitmap is not enabled, it's safe to submit the io directly, and
	 * this can get optimal performance.
	 */
	if (!md_bitmap_enabled(mddev, true)) {
		raid1_submit_write(bio);
		return true;
	}

	cb = blk_check_plugged(unplug, mddev, sizeof(*plug));
	if (!cb)
		return false;

	plug = container_of(cb, struct raid1_plug_cb, cb);
	bio_list_add(&plug->pending, bio);
	if (++plug->count / MAX_PLUG_BIO >= copies) {
		list_del(&cb->list);
		cb->callback(cb, false);
	}


	return true;
}

/* Block size used when narrowing a write error down to badblocks granularity. */
static inline int rdev_bb_block_sectors(struct md_rdev *rdev)
{
	int lbs = bdev_logical_block_size(rdev->bdev) >> 9;

	if (rdev->badblocks.shift < 0)
		return lbs;
	return roundup(1 << rdev->badblocks.shift, lbs);
}

/*
 * current->bio_list will be set under submit_bio() context, in this case bitmap
 * io will be added to the list and wait for current io submission to finish,
 * while current io submission must wait for bitmap io to be done. In order to
 * avoid such deadlock, submit bitmap io asynchronously.
 */
static inline void raid1_prepare_flush_writes(struct mddev *mddev)
{
	mddev->bitmap_ops->unplug(mddev, current->bio_list == NULL);
}

static inline void flush_bio_list(struct mddev *mddev, struct bio *bio,
				  wait_queue_head_t *wait)
{
	/* flush any pending bitmap writes to disk before proceeding w/ I/O */
	raid1_prepare_flush_writes(mddev);
	if (wq_has_sleeper(wait))
		wake_up(wait);

	while (bio) { /* submit pending writes */
		struct bio *next = bio->bi_next;

		raid1_submit_write(bio);
		bio = next;
		cond_resched();
	}
}

/*
 * Used by fix_read_error() to decay the per rdev read_errors.
 * We halve the read error count for every hour that has elapsed
 * since the last recorded read error.
 */
static inline void check_decay_read_errors(struct mddev *mddev, struct md_rdev *rdev)
{
	long cur_time_mon;
	unsigned long hours_since_last;
	unsigned int read_errors = atomic_read(&rdev->read_errors);

	cur_time_mon = ktime_get_seconds();

	if (rdev->last_read_error == 0) {
		/* first time we've seen a read error */
		rdev->last_read_error = cur_time_mon;
		return;
	}

	hours_since_last = (long)(cur_time_mon -
			    rdev->last_read_error) / 3600;

	rdev->last_read_error = cur_time_mon;

	/*
	 * if hours_since_last is > the number of bits in read_errors
	 * just set read errors to 0. We do this to avoid
	 * overflowing the shift of read_errors by hours_since_last.
	 */
	if (hours_since_last >= 8 * sizeof(read_errors))
		atomic_set(&rdev->read_errors, 0);
	else
		atomic_set(&rdev->read_errors, read_errors >> hours_since_last);
}

static inline bool exceed_read_errors(struct mddev *mddev, struct md_rdev *rdev)
{
	int max_read_errors = atomic_read(&mddev->max_corr_read_errors);
	int read_errors;

	check_decay_read_errors(mddev, rdev);
	read_errors =  atomic_inc_return(&rdev->read_errors);
	if (read_errors > max_read_errors) {
		pr_notice("md/"RAID_1_10_NAME":%s: %pg: Raid device exceeded read_error threshold [cur %d:max %d]\n",
			  mdname(mddev), rdev->bdev, read_errors, max_read_errors);
		pr_notice("md/"RAID_1_10_NAME":%s: %pg: Failing raid device\n",
			  mdname(mddev), rdev->bdev);
		md_error(mddev, rdev);
		return true;
	}

	return false;
}

/**
 * raid1_check_read_range() - check a given read range for bad blocks,
 * available read length is returned;
 * @rdev: the rdev to read;
 * @this_sector: read position;
 * @len: read length;
 *
 * helper function for read_balance()
 *
 * 1) If there are no bad blocks in the range, @len is returned;
 * 2) If the range are all bad blocks, 0 is returned;
 * 3) If there are partial bad blocks:
 *  - If the bad block range starts after @this_sector, the length of first
 *  good region is returned;
 *  - If the bad block range starts before @this_sector, 0 is returned and
 *  the @len is updated to the offset into the region before we get to the
 *  good blocks;
 */
static inline int raid1_check_read_range(struct md_rdev *rdev,
					 sector_t this_sector, int *len)
{
	sector_t first_bad;
	sector_t bad_sectors;

	/* no bad block overlap */
	if (!is_badblock(rdev, this_sector, *len, &first_bad, &bad_sectors))
		return *len;

	/*
	 * bad block range starts offset into our range so we can return the
	 * number of sectors before the bad blocks start.
	 */
	if (first_bad > this_sector)
		return first_bad - this_sector;

	/* read range is fully consumed by bad blocks. */
	if (this_sector + *len <= first_bad + bad_sectors)
		return 0;

	/*
	 * final case, bad block range starts before or at the start of our
	 * range but does not cover our entire range so we still return 0 but
	 * update the length with the number of sectors before we get to the
	 * good ones.
	 */
	*len = first_bad + bad_sectors - this_sector;
	return 0;
}

/*
 * Check if read should choose the first rdev.
 *
 * Balance on the whole device if no resync is going on (recovery is ok) or
 * below the resync window. Otherwise, take the first readable disk.
 */
static inline bool raid1_should_read_first(struct mddev *mddev,
					   sector_t this_sector, int len)
{
	if ((mddev->resync_offset < this_sector + len))
		return true;

	if (mddev_is_clustered(mddev) &&
	    mddev->cluster_ops->area_resyncing(mddev, READ, this_sector,
					       this_sector + len))
		return true;

	return false;
}

/*
 * bio with REQ_RAHEAD can fail at anytime, before such IO is submitted to the
 * underlying disks, hence don't record badblocks or retry in this case.
 *
 * BLK_STS_INVAL means the bio was not valid for the underlying device. This
 * is a user error, not a device failure, so retrying or recording bad blocks
 * would be wrong.
 */
static inline bool raid1_should_handle_error(struct bio *bio)
{
	return !(bio->bi_opf & REQ_RAHEAD) && bio->bi_status != BLK_STS_INVAL;
}

static inline void raid1_write_error(struct mddev *mddev, struct md_rdev *rdev,
				     struct bio *bio, bool allow_failfast)
{
	/*
	 * The peer/member pairing failed, not the member: keep the range
	 * fenced, but neither replace nor fail the member.
	 */
	if (bio->bi_status == BLK_STS_P2PDMA) {
		set_bit(WriteErrorSeen, &rdev->flags);
		return;
	}

	rdev_record_write_error(rdev);

	if (allow_failfast && test_bit(FailFast, &rdev->flags) &&
	    (bio->bi_opf & MD_FAILFAST))
		md_error(mddev, rdev);
}

/*
 * Record the first P2P-window FAILURE verdict per member, for
 * /sys/block/mdX/md/p2pdma_status, and log it once per member so a failure
 * is greppable in dmesg without polling sysfs.
 *
 * FAILURES ONLY -- there is deliberately no "ok" verdict. The callers gate
 * this on "the completion carries BLK_STS_P2PDMA, or the array is currently
 * advertising P2P". Once an array advertises, the first completion of ANY
 * kind latches, and in production that is essentially always an ordinary
 * host-page write (mkfs, journal, metadata). A first-write-wins latch with
 * an "ok" state would therefore pin to "ok" immediately and never record
 * the later P2P failure -- destroying exactly the discrimination this
 * report exists to provide. Dropping "ok" makes observed=none mean "no P2P
 * failure seen", which is both honest and useful, and needs no submit-time
 * P2P tag to stay that way.
 *
 * Diagnostics only: this must never influence an I/O decision, so it is a
 * plain unlocked store of a one-shot value -- a race between two first
 * failures can only pick one of two truthful answers, and at worst logs the
 * line twice. The pr_info deliberately precedes the store so the tail of
 * this function stays a stable context anchor for
 * dkms/patches/0008-p2pdma-feature-flag-gating.patch.
 */
static inline void raid1_p2pdma_observe(struct md_rdev *rdev, blk_status_t sts)
{
	u8 v;

	if (!sts || rdev->p2pdma_observed)
		return;
	v = (sts == BLK_STS_P2PDMA) ? 1 : 2;
	pr_info("md/%s: %pg: %s (status=%u); see p2pdma_status\n",
		mdname(rdev->mddev), rdev->bdev,
		v == 1 ? "no P2P path for peer pages" :
			 "I/O error while the array advertises P2P",
		(unsigned int)(__force u8)sts);
	rdev->p2pdma_observed = v;
}

/*
 * Whether the array is currently advertising PCI P2PDMA, for gating the
 * latch above. This deliberately reads the live queue feature bit rather
 * than recomputing the policy via raid1_can_advertise_p2pdma(): the latter
 * walks the full rdev list, which is safe only under reconfig_mutex (see its
 * callers), not from this unlocked bio completion path. mddev->gendisk is
 * NULL under dm-raid, which never sets up P2PDMA queue limits (see
 * raid1_p2pdma_reeval_on_change()).
 */
static inline bool raid1_p2pdma_is_advertising(struct mddev *mddev)
{
	return !mddev_is_dm(mddev) &&
	       blk_queue_pci_p2pdma(mddev->gendisk->queue);
}

/*
 * Advertise PCI P2PDMA only when every non-faulty member can do it, unless
 * overridden by the p2pdma_advertise=always|never module parameter.
 * BLK_FEAT_PCI_P2PDMA is excluded from BLK_FEAT_INHERIT_MASK, so md sets it
 * explicitly: in the default "auto" policy, only when every member can
 * DMA-map P2P (GPU) source pages, since md is a pure router that never
 * touches the pages, but each member maps them, so a member without P2P
 * support must not be handed P2P I/O. "always" forces the advertisement on
 * regardless of member capability (e.g. when a P2P-capable path hides behind
 * a non-advertising gendisk, such as an nvme-rdma namespace behind an nvme
 * multipath head); "never" forces it off.
 */
static bool raid1_can_advertise_p2pdma(struct mddev *mddev)
{
	struct md_rdev *rdev;
	bool any = false;

	if (p2pdma_advertise == 1)		/* always */
		return true;
	if (p2pdma_advertise == 2)		/* never */
		return false;

	rdev_for_each(rdev, mddev) {
		if (test_bit(Faulty, &rdev->flags))
			continue;
		if (!blk_queue_pci_p2pdma(bdev_get_queue(rdev->bdev)))
			return false;
		any = true;
	}
	return any;
}

/*
 * Re-evaluate the P2PDMA advertise after the member set changes.
 *
 * Do NOT simply clear the bit on a non-P2P add: that ignores
 * p2pdma_advertise=always, and on a kernel where a P2P-capable path hides
 * behind a non-advertising gendisk (nvme-rdma under a multipath head) any
 * routine path event would then silently drop the array out of the P2P path
 * until it is restarted. Re-running the full policy also lets a hot-REMOVE of
 * the offending member restore the advertise.
 *
 * mddev->gendisk is NULL when this mddev is hosted under dm-raid
 * (mddev_is_dm()); such arrays never set up P2PDMA limits at run() time
 * either (see raid1_run()/raid10_run()), so skip them here too.
 */
static void raid1_p2pdma_reeval_on_change(struct mddev *mddev)
{
	struct queue_limits lim;
	struct request_queue *q;
	bool advertise;

	if (mddev_is_dm(mddev))
		return;

	q = mddev->gendisk->queue;
	advertise = raid1_can_advertise_p2pdma(mddev);
	if (!!blk_queue_pci_p2pdma(q) == advertise)
		return;

	lim = queue_limits_start_update(q);
	if (advertise)
		lim.features |= BLK_FEAT_PCI_P2PDMA;
	else
		lim.features &= ~BLK_FEAT_PCI_P2PDMA;
	queue_limits_commit_update(q, &lim);
}
