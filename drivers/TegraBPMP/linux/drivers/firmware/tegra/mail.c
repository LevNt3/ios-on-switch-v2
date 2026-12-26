/*
 * Copyright (c) 2013-2018, NVIDIA CORPORATION.  All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/semaphore.h>
#include <linux/slab.h>
#include <soc/tegra/bpmp_abi.h>
#include <soc/tegra/fuse.h>
#include <soc/tegra/tegra_bpmp.h>
#include "bpmp.h"

#define CHANNEL_TIMEOUT		(timeout_mul * USEC_PER_SEC)
#define THREAD_CH_TIMEOUT	(timeout_mul * USEC_PER_SEC)

static unsigned int timeout_mul = 4;
struct channel_data channel_area[NR_MAX_CHANNELS];
static struct completion *completion;
static DEFINE_SPINLOCK(lock);
static const struct channel_cfg *channel_cfg;
static const struct mail_ops *mail_ops;

static inline const struct mail_ops *bpmp_mail_ops(void)
{
	return __atomic_load_n(&mail_ops, __ATOMIC_ACQUIRE);
}

uint32_t tegra_bpmp_mail_readl(int ch, int offset)
{
	return readl(channel_area[ch].ib->data + offset);
}
EXPORT_SYMBOL(tegra_bpmp_mail_readl);

int tegra_bpmp_read_data(unsigned int ch, void *data, size_t sz)
{
	void __iomem *addr;
	unsigned int m;

	if (!data || sz > MSG_DATA_MIN_SZ)
		return -EINVAL;

	m = (1u << ch) & channel_cfg->channel_mask;
	if (!m)
		return -EINVAL;

	addr = (void __iomem*)channel_area[ch].ib->data;

	memcpy_fromio(data, addr, sz);

	return 0;
}
EXPORT_SYMBOL(tegra_bpmp_read_data);

void tegra_bpmp_mail_return_data(int ch, int code, void *data, int sz)
{
	const struct mail_ops *ops = bpmp_mail_ops();

	if (ops && ops->return_data)
		ops->return_data(ops, ch, code, data, sz);
}
EXPORT_SYMBOL(tegra_bpmp_mail_return_data);

void tegra_bpmp_mail_return(int ch, int code, int v)
{
	tegra_bpmp_mail_return_data(ch, code, &v, sizeof(v));
}
EXPORT_SYMBOL(tegra_bpmp_mail_return);

static unsigned int to_reclaim;
static unsigned int to_complete;
static unsigned int tch_free;
static struct semaphore tch_sem;

static struct completion *bpmp_completion_obj(int ch)
{
	unsigned int i;

	i = ch - channel_cfg->thread_ch_0;

	if (i >= channel_cfg->thread_ch_cnt)
		return NULL;

	return completion + i;
}

void bpmp_handle_irq(unsigned int chidx)
{
	const struct mail_ops *ops = bpmp_mail_ops();
	struct completion *to_wake[NR_MAX_CHANNELS];
	unsigned int wake_cnt = 0;
	unsigned int reclaimed = 0;
	unsigned int m;
	unsigned long flags;
	int ch;
	int i;

	if (!ops)
		return;

	if (chidx >= channel_cfg->ib_ch_cnt)
		return;

	ch = channel_cfg->ib_ch_0 + chidx;

	if (ops->slave_signalled(ops, ch))
		bpmp_handle_mail((int)readl(&channel_area[ch].ib->code), ch);

	spin_lock_irqsave(&lock, flags);

	for (i = 0; i < channel_cfg->thread_ch_cnt && to_complete; i++) {
		ch = channel_cfg->thread_ch_0 + i;
		m = 1u << ch;
		if (ops->master_acked(ops, ch) && (to_complete & m)) {
			struct mb_data *p = channel_area[ch].ob;

			to_complete &= ~m;
			if (!(readl(&p->flags) & RING_DOORBELL))
				continue;
			if (to_reclaim & m) {
				ops->free_master(ops, ch);
				to_reclaim &= ~m;
				tch_free |= m;
				reclaimed++;
			} else {
				struct completion *w = bpmp_completion_obj(ch);

				if (w && wake_cnt < ARRAY_SIZE(to_wake))
					to_wake[wake_cnt++] = w;
			}
		}
	}

	spin_unlock_irqrestore(&lock, flags);

	while (reclaimed--)
		up(&tch_sem);
	for (i = 0; i < wake_cnt; i++)
		complete(to_wake[i]);
}

/* SWITCH: the per-CPU atomic channels' send (tegra_bpmp_send_receive_atomic, for callers with interrupts off) is not
 * built: it polls the channel for the BPMP's ack, and nothing here sends with interrupts off. Every request takes a
 * thread channel, whose answer raises the doorbell interrupt (bpmp_trywait). */
static void __bpmp_write_ch(const struct mail_ops *ops, int ch, int mrq, int flags, void *data, int sz)
{
	struct mb_data *p = channel_area[ch].ob;
	void __iomem *addr;

	writel_relaxed((u32)mrq, &p->code);
	writel_relaxed((u32)flags, &p->flags);

	if (data) {
		addr = (void __iomem *)p->data;
		memcpy_toio(addr, data, sz);
	}

	ops->signal_slave(ops, ch);
}

static int bpmp_write_threaded_ch(const struct mail_ops *ops, int *ch, int mrq, void *data, int sz)
{
	unsigned long flags;
	unsigned int m;
	int ret;

	spin_lock_irqsave(&lock, flags);

	if (!tch_free) {
		spin_unlock_irqrestore(&lock, flags);
		return -EBUSY;
	}

	*ch = __ffs(tch_free);

	ret = ops->master_free(ops, *ch) ? 0 : -EFAULT;

	if (!ret) {
		m = 1u << *ch;
		tch_free &= ~m;
		__bpmp_write_ch(ops, *ch, mrq, DO_ACK | RING_DOORBELL, data, sz);
		to_complete |= m;
	}

	spin_unlock_irqrestore(&lock, flags);

	if (ret)
		pr_err("bpmp: channel %d is not free to write\n", *ch);

	return ret;
}

static int __bpmp_read_ch(const struct mail_ops *ops, int ch, void *data, int sz)
{
	struct mb_data *p = channel_area[ch].ib;
	const int code = (int)readl(&p->code);
	void __iomem *addr;

	if (data) {
		addr = (void __iomem*) p->data;
		memcpy_fromio(data, addr, sz);
	}

	ops->free_master(ops, ch);

	return code;
}

static int bpmp_read_ch(const struct mail_ops *ops, int ch, void *data, int sz)
{
	unsigned long flags;
	int r;

	spin_lock_irqsave(&lock, flags);
	r = __bpmp_read_ch(ops, ch, data, sz);
	tch_free |= (1u << ch);
	spin_unlock_irqrestore(&lock, flags);

	return r;
}

static int bpmp_valid_txfer(void *ob_data, int ob_sz, void *ib_data, int ib_sz)
{
	return ob_sz >= 0 &&
			ob_sz <= MSG_DATA_MIN_SZ &&
			ib_sz >= 0 &&
			ib_sz <= MSG_DATA_MIN_SZ &&
			(!ob_sz || ob_data) &&
			(!ib_sz || ib_data);
}

static void bpmp_format_req(char *fmt, size_t len, uint8_t *data, size_t sz)
{
	size_t ne;
	size_t i;
	int n;

	for (i = 0; i < sz; i++) {
		ne = sz - i - 1;
		n = snprintf(fmt, len, ne ? "0x%02x " : "0x%02x", data[i]);
		if (n >= len)
			break;
		fmt += n;
		len -= n;
	}
}

static void bpmp_dump_req(int ch)
{
	char fmt[MSG_DATA_MIN_SZ * 5] = "";
	struct mb_data d;
	struct mb_data *p = channel_area[ch].ob;

	memcpy_fromio(&d, p, sizeof(d));
	bpmp_format_req(fmt, sizeof(fmt), d.data, sizeof(d.data));
	pr_err("ch %d mrq %d data <%s>\n", ch, d.code, fmt);
}

static int bpmp_trywait(const struct mail_ops *ops, int ch, int mrq, void *ob_data, int ob_sz)
{
	char fmt[MSG_DATA_MIN_SZ * 5] = "";
	struct completion *w;
	unsigned long timeout;
	unsigned long rt;
	unsigned long et;
	unsigned long flags;

	w = bpmp_completion_obj(ch);
	timeout = usecs_to_jiffies(THREAD_CH_TIMEOUT);
	rt = wait_for_completion_timeout(w, timeout);
	if (rt) {
		et = timeout - rt;
		if (et > timeout / 4)
			pr_warn("bpmp: mrq %d took %u us\n",
					mrq, jiffies_to_usecs(et));
		return 0;
	}

	spin_lock_irqsave(&lock, flags);

	if (ops->master_acked(ops, ch)) {
		spin_unlock_irqrestore(&lock, flags);
		/* SWITCH: the BPMP answered but its doorbell never reached the CPU. That is a lost
		 * interrupt, which this port does not paper over (no polled mode): panic with the
		 * doorbell and GIC state instead of taking the answer late. */
		bpxnu_doorbell_lost(ch, mrq);
		return 0;
	}

	to_reclaim |= 1u << ch;

	spin_unlock_irqrestore(&lock, flags);

	bpmp_format_req(fmt, sizeof(fmt), ob_data, ob_sz);
	pr_err("%s() timed out (ch %d mrq %d data <%s>)\n",
			__func__, ch, mrq, fmt);
	WARN_ON(1);

	return -ETIMEDOUT;
}

int tegra_bpmp_send_receive(int mrq, void *ob_data, int ob_sz,
		void *ib_data, int ib_sz)
{
	const struct mail_ops *ops;
	int ch;
	int r;

	if (WARN_ON(irqs_disabled()))
		return -EPERM;

	if (!bpmp_valid_txfer(ob_data, ob_sz, ib_data, ib_sz))
		return -EINVAL;

	ops = bpmp_mail_ops();
	if (!ops)
		return -ENODEV;

	r = down_timeout(&tch_sem, usecs_to_jiffies(THREAD_CH_TIMEOUT));
	if (r) {
		pr_err("%s() down_timeout return %d\n", __func__, r);
		pr_err("tch_free 0x%x to_complete 0x%x\n",
				tch_free, to_complete);
		return r;
	}

	r = bpmp_write_threaded_ch(ops, &ch, mrq, ob_data, ob_sz);
	if (r)
		goto out;

	if (ops->ring_doorbell)
		ops->ring_doorbell(ch);

	r = bpmp_trywait(ops, ch, mrq, ob_data, ob_sz);
	if (r)
		return r;

	r = bpmp_read_ch(ops, ch, ib_data, ib_sz);

out:
	up(&tch_sem);

	return r;
}
EXPORT_SYMBOL(tegra_bpmp_send_receive);

int tegra_bpmp_running(void)
{
	return bpmp_mail_ops() ? 1 : 0;
}
EXPORT_SYMBOL(tegra_bpmp_running);

void tegra_bpmp_resume(void)
{
	const struct mail_ops *ops = bpmp_mail_ops();

	if (ops && ops->resume)
		ops->resume();
}

int tegra_bpmp_suspend(void)
{
	const struct mail_ops *ops = bpmp_mail_ops();
	unsigned long flags;
	unsigned int pending;

	spin_lock_irqsave(&lock, flags);
	pending = to_complete;
	spin_unlock_irqrestore(&lock, flags);

	if (pending) {
		unsigned int i;
		pr_err("%s() channels waiting (to_complete 0x%x)\n",
				__func__, pending);
		for (i = 0; i < 32; ++i) {
			if (pending & (1u << i)) {
				bpmp_dump_req(i);
			}
		}
		return -EBUSY;
	}

	if (ops && ops->suspend)
		ops->suspend();

	return 0;
}

static int bpmp_init_completion(int cnt)
{
	int i;

	completion = kcalloc(cnt, sizeof(*completion), GFP_KERNEL);
	if (!completion)
		return -ENOMEM;

	for (i = 0; i < cnt; i++)
		init_completion(completion + i);

	return 0;
}

int bpmp_mail_init(const struct channel_cfg *cfg, const struct mail_ops *ops,
		struct device_node *of_node)
{
	int r;

	r = ops->init_prepare ? ops->init_prepare() : 0;
	if (r) {
		pr_err("bpmp: mail init prepare failed (%d)\n", r);
		return r;
	}

	tch_free = (1 << cfg->thread_ch_cnt) - 1;
	tch_free <<= cfg->thread_ch_0;

	sema_init(&tch_sem, cfg->thread_ch_cnt);

	r = bpmp_init_completion(cfg->thread_ch_cnt);
	if (r)
		return r;

	r = ops->init_irq ? ops->init_irq(cfg->ib_ch_cnt) : 0;
	if (r) {
		pr_err("bpmp: irq init failed (%d)\n", r);
		goto err_free_completion;
	}

	r = bpmp_mailman_init();
	if (r) {
		pr_err("bpmp: mailman init failed (%d)\n", r);
		goto err_free_completion;
	}

	r = ops->connect(cfg, ops, of_node);
	if (r) {
		pr_err("bpmp: connect failed (%d)\n", r);
		goto err_free_completion;
	}

	if (!tegra_platform_is_silicon())
		timeout_mul = 600;

	channel_cfg = cfg;

	__atomic_store_n(&mail_ops, ops, __ATOMIC_RELEASE);

	pr_info("bpmp: mail init ok\n");

	return 0;

err_free_completion:
	kfree(completion);
	completion = NULL;
	return r;
}
