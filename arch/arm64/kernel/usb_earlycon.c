// SPDX-License-Identifier: GPL-2.0-only
/*
 * SharkLE early boot console. Preserve the address, data toggle and FIFO
 * layout negotiated by the bootloader, and reclaim EP5 IN and EP6 OUT for PIO.
 */

#include <linux/bits.h>
#include <linux/console.h>
#include <linux/export.h>
#include <linux/fs.h>
#include <linux/hrtimer.h>
#include <linux/io.h>
#include <linux/kfifo.h>
#include <linux/minmax.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/of_fdt.h>
#include <linux/usb/musb-earlycon.h>
#include <asm/early_ioremap.h>
#include <asm/fixmap.h>

/* Flat MUSB register layout used by the SharkLE controller. */
#define MUSB_FADDR		0x00
#define MUSB_POWER		0x01
#define MUSB_POWER_SOFTCONN	BIT(6)
#define MUSB_DEVCTL		0x60
#define MUSB_DEVCTL_HM		BIT(2)
#define MUSB_TXMAXP		0x00
#define MUSB_TXCSR		0x02
#define MUSB_TXCSR_TXPKTRDY	BIT(0)
#define MUSB_TXCSR_FIFONOTEMPTY	BIT(1)
#define MUSB_TXCSR_P_UNDERRUN	BIT(2)
#define MUSB_TXCSR_P_SENDSTALL	BIT(4)
#define MUSB_TXCSR_P_SENTSTALL	BIT(5)
#define MUSB_TXCSR_P_INCOMPTX	BIT(7)
#define MUSB_TXCSR_DMAMODE	BIT(10)
#define MUSB_TXCSR_DMAENAB	BIT(12)
#define MUSB_TXCSR_MODE		BIT(13)
#define MUSB_TXCSR_P_ISO	BIT(14)
#define MUSB_TXCSR_AUTOSET	BIT(15)
#define MUSB_TXCSR_P_WZC_BITS	(MUSB_TXCSR_FIFONOTEMPTY | \
				 MUSB_TXCSR_P_UNDERRUN | \
				 MUSB_TXCSR_P_SENTSTALL | \
				 MUSB_TXCSR_P_INCOMPTX)

#define MUSB_RXMAXP		0x04
#define MUSB_RXCSR		0x06
#define MUSB_RXCOUNT		0x08
#define MUSB_RXCSR_RXPKTRDY	BIT(0)
#define MUSB_RXCSR_P_OVERRUN	BIT(2)
#define MUSB_RXCSR_FLUSHFIFO	BIT(4)
#define MUSB_RXCSR_P_SENDSTALL	BIT(5)
#define MUSB_RXCSR_P_SENTSTALL	BIT(6)
#define MUSB_RXCSR_CLRDATATOG	BIT(7)
#define MUSB_RXCSR_DMAMODE	BIT(11)
#define MUSB_RXCSR_DMAENAB	BIT(13)
#define MUSB_RXCSR_P_ISO		BIT(14)
#define MUSB_RXCSR_AUTOCLEAR	BIT(15)
#define MUSB_RXCSR_P_WZC_BITS	(MUSB_RXCSR_RXPKTRDY | \
				 MUSB_RXCSR_P_OVERRUN | \
				 MUSB_RXCSR_P_SENTSTALL)

#define SHARKLE_MUSB_PA		0x20200000UL
#define SHARKLE_AP_AHB_PA	0x20e00000UL
#define SHARKLE_OTG_EB		BIT(4)
#define SHARKLE_OTG_SET		0x1000
#define SHARKLE_OTG_CLR		0x2000
#define SHARKLE_AHB_SIZE	(SHARKLE_OTG_CLR + sizeof(u32))
#define SHARKLE_EP5_REGS	0x150
#define SHARKLE_EP5_FIFO	0x34
#define SHARKLE_EP6_REGS		0x160
#define SHARKLE_EP6_FIFO		0x38
#define MUSB_EC_TX_POLLS	10000

/* Spreadtrum DMA, RX channel 21 (EP6 + 15). Offsets within bank 0x1000. */
#define SHARKLE_DMA_BANK	0x1000
#define SHARKLE_EP6_DMA		(0xc00 + (21 - 1) * 0x20)
#define SHARKLE_DMA_PAUSE	0x00
#define SHARKLE_DMA_CFG		0x04
#define SHARKLE_DMA_INTR	0x08
#define SHARKLE_DMA_ADDR	0x0c
#define SHARKLE_DMA_LIST	0x14
#define SHARKLE_DMA_ENABLE	BIT(0)
#define SHARKLE_DMA_CLEAR	BIT(15)
#define SHARKLE_DMA_CLEARED	BIT(31)
#define SHARKLE_DMA_ACK_INTR	GENMASK(28, 24)

#define U2S_RX_MAX_PACKET	512
#define U2S_RX_FIFO_SIZE	4096
#define U2S_IDLE_POLL_US		10000
#define U2S_ACTIVE_POLL_US	250
#define U2S_ACTIVE_MS		25

static unsigned int musb_ec_packet;
static unsigned int musb_rx_packet;
static bool musb_console_registered;
static bool musb_inherited;
static bool musb_u2s_registered;
static bool musb_u2s_opened;
static ktime_t musb_u2s_active_until;
static struct hrtimer musb_u2s_timer;
static DEFINE_RAW_SPINLOCK(musb_io_lock);
static DEFINE_MUTEX(musb_u2s_device_lock);
static DEFINE_MUTEX(musb_u2s_open_lock);
static DEFINE_MUTEX(musb_u2s_read_lock);
static DEFINE_MUTEX(musb_u2s_write_lock);
static DECLARE_WAIT_QUEUE_HEAD(musb_u2s_rx_wait);
static DECLARE_WAIT_QUEUE_HEAD(musb_u2s_tx_wait);
static DEFINE_KFIFO(musb_u2s_rx, u8, U2S_RX_FIFO_SIZE);

static void __iomem *musb_ec_base(void)
{
	return (void __iomem *)__fix_to_virt(FIX_MUSB_EARLYCON);
}

static bool musb_ec_connected(void)
{
	void __iomem *ahb = (void __iomem *)__fix_to_virt(FIX_MUSB_EARLYCON_AHB);
	void __iomem *base = musb_ec_base();

	return musb_inherited && (readl(ahb) & SHARKLE_OTG_EB) &&
	       (readb(base + MUSB_POWER) & MUSB_POWER_SOFTCONN) &&
	       !(readb(base + MUSB_DEVCTL) & MUSB_DEVCTL_HM) &&
	       readb(base + MUSB_FADDR);
}

static int musb_ec_send(const char *s, unsigned int len)
{
	void __iomem *base = musb_ec_base();
	void __iomem *txcsr = base + SHARKLE_EP5_REGS + MUSB_TXCSR;
	u16 csr;

	if (!musb_ec_connected())
		return -ENODEV;

	csr = readw(txcsr);
	if (csr & MUSB_TXCSR_P_SENDSTALL)
		return -EPIPE;
	if (csr & MUSB_TXCSR_TXPKTRDY)
		return -EAGAIN;

	while (len--)
		writeb(*s++, base + SHARKLE_EP5_FIFO);
	writew((csr | MUSB_TXCSR_P_WZC_BITS | MUSB_TXCSR_TXPKTRDY) &
	       ~MUSB_TXCSR_P_UNDERRUN, txcsr);
	return 0;
}

static void musb_ec_write(struct console *con, const char *s, unsigned int n)
{
	while (n) {
		unsigned int chunk = min(n, musb_ec_packet);
		unsigned int polls = MUSB_EC_TX_POLLS;
		unsigned long flags;
		int ret = -EAGAIN;

		/* A panic can stop a CPU that holds the peripheral lock. */
		do {
			if (raw_spin_trylock_irqsave(&musb_io_lock, flags)) {
				ret = musb_ec_send(s, chunk);
				raw_spin_unlock_irqrestore(&musb_io_lock, flags);
			}
			if (ret != -EAGAIN)
				break;
			cpu_relax();
		} while (--polls);

		if (ret)
			return;
		s += chunk;
		n -= chunk;
	}
}

static __poll_t musb_u2s_events(void)
{
	void __iomem *txcsr = musb_ec_base() + SHARKLE_EP5_REGS + MUSB_TXCSR;
	unsigned long flags;
	__poll_t events = 0;
	u16 csr;

	raw_spin_lock_irqsave(&musb_io_lock, flags);
	if (!musb_ec_connected()) {
		events = EPOLLERR | EPOLLHUP;
	} else {
		csr = readw(txcsr);
		if (csr & MUSB_TXCSR_P_SENDSTALL)
			events = EPOLLERR;
		else if (!(csr & MUSB_TXCSR_TXPKTRDY))
			events = EPOLLOUT | EPOLLWRNORM;
	}
	if (!kfifo_is_empty(&musb_u2s_rx))
		events |= EPOLLIN | EPOLLRDNORM;
	raw_spin_unlock_irqrestore(&musb_io_lock, flags);
	return events;
}

static bool musb_u2s_receive(void)
{
	void __iomem *base = musb_ec_base();
	void __iomem *ep = base + SHARKLE_EP6_REGS;
	u8 buf[U2S_RX_MAX_PACKET];
	unsigned int len;
	u16 csr;

	csr = readw(ep + MUSB_RXCSR);
	if (!(csr & MUSB_RXCSR_RXPKTRDY))
		return false;

	len = readw(ep + MUSB_RXCOUNT);
	if (len > musb_rx_packet) {
		/* Discard an invalid FIFO count and leave the data toggle intact. */
		csr &= ~(MUSB_RXCSR_CLRDATATOG | MUSB_RXCSR_RXPKTRDY);
		writew(csr | MUSB_RXCSR_FLUSHFIFO, ep + MUSB_RXCSR);
		return false;
	}
	if (len > kfifo_avail(&musb_u2s_rx))
		return false;

	ioread8_rep(base + SHARKLE_EP6_FIFO, buf, len);
	kfifo_in(&musb_u2s_rx, buf, len);

	csr |= MUSB_RXCSR_P_WZC_BITS;
	csr &= ~(MUSB_RXCSR_CLRDATATOG | MUSB_RXCSR_RXPKTRDY);
	writew(csr, ep + MUSB_RXCSR);
	return len != 0;
}

static enum hrtimer_restart musb_u2s_service(struct hrtimer *timer)
{
	ktime_t now = hrtimer_cb_get_time(timer);
	unsigned int interval;
	unsigned long flags;
	__poll_t events, tx_events;
	bool received = false;

	raw_spin_lock_irqsave(&musb_io_lock, flags);
	if (!musb_inherited || !musb_u2s_opened) {
		raw_spin_unlock_irqrestore(&musb_io_lock, flags);
		return HRTIMER_NORESTART;
	}
	if (musb_ec_connected()) {
		received = musb_u2s_receive();
		if (received)
			musb_u2s_active_until = ktime_add_ms(now, U2S_ACTIVE_MS);
	}
	/* EP6 can NAK the next packet until software drains the current one. */
	interval = ktime_before(now, musb_u2s_active_until) ?
		U2S_ACTIVE_POLL_US : U2S_IDLE_POLL_US;
	raw_spin_unlock_irqrestore(&musb_io_lock, flags);

	events = musb_u2s_events();
	if (received || (events & EPOLLHUP))
		wake_up_interruptible_poll(&musb_u2s_rx_wait,
					   events & (EPOLLIN | EPOLLRDNORM | EPOLLERR | EPOLLHUP));
	tx_events = events & (EPOLLOUT | EPOLLWRNORM | EPOLLERR | EPOLLHUP);
	if (tx_events)
		wake_up_interruptible_poll(&musb_u2s_tx_wait, tx_events);

	hrtimer_forward_now(timer, ns_to_ktime(interval * NSEC_PER_USEC));
	return HRTIMER_RESTART;
}

static int musb_u2s_open(struct inode *inode, struct file *file)
{
	unsigned long flags;
	int ret = 0;

	mutex_lock(&musb_u2s_open_lock);
	raw_spin_lock_irqsave(&musb_io_lock, flags);
	if (!musb_ec_connected()) {
		ret = -ENODEV;
	} else if (musb_u2s_opened) {
		ret = -EBUSY;
	} else {
		kfifo_reset(&musb_u2s_rx);
		musb_u2s_opened = true;
		musb_u2s_active_until = 0;
	}
	raw_spin_unlock_irqrestore(&musb_io_lock, flags);
	if (!ret)
		hrtimer_start(&musb_u2s_timer, 0, HRTIMER_MODE_REL);
	mutex_unlock(&musb_u2s_open_lock);
	return ret ?: stream_open(inode, file);
}

static int musb_u2s_close(struct inode *inode, struct file *file)
{
	unsigned long flags;

	mutex_lock(&musb_u2s_open_lock);
	raw_spin_lock_irqsave(&musb_io_lock, flags);
	musb_u2s_opened = false;
	raw_spin_unlock_irqrestore(&musb_io_lock, flags);
	hrtimer_cancel(&musb_u2s_timer);
	mutex_unlock(&musb_u2s_open_lock);
	return 0;
}

static ssize_t musb_u2s_read(struct file *file, char __user *buf, size_t len,
			     loff_t *pos)
{
	unsigned int copied = 0;
	int ret;

	if (!len)
		return 0;
	if (file->f_flags & O_NONBLOCK) {
		if (!mutex_trylock(&musb_u2s_read_lock))
			return -EAGAIN;
	} else {
		ret = mutex_lock_interruptible(&musb_u2s_read_lock);
		if (ret)
			return ret;
	}

	if (kfifo_is_empty(&musb_u2s_rx) && !(file->f_flags & O_NONBLOCK)) {
		ret = wait_event_interruptible(musb_u2s_rx_wait,
				musb_u2s_events() & (EPOLLIN | EPOLLHUP));
		if (ret)
			goto unlock;
	}
	if (kfifo_is_empty(&musb_u2s_rx))
		ret = musb_u2s_events() & EPOLLHUP ? -ENODEV : -EAGAIN;
	else
		ret = kfifo_to_user(&musb_u2s_rx, buf, min_t(size_t, len, U2S_RX_FIFO_SIZE),
				   &copied);

unlock:
	mutex_unlock(&musb_u2s_read_lock);
	return copied ? (ssize_t)copied : ret;
}

static ssize_t musb_u2s_write(struct file *file, const char __user *buf,
			      size_t len, loff_t *pos)
{
	u8 data[64];
	size_t written = 0;
	unsigned long flags;
	int ret = 0;

	if (!len)
		return 0;
	if (file->f_flags & O_NONBLOCK) {
		if (!mutex_trylock(&musb_u2s_write_lock))
			return -EAGAIN;
	} else {
		ret = mutex_lock_interruptible(&musb_u2s_write_lock);
		if (ret)
			return ret;
	}

	while (written < len) {
		unsigned int chunk = min_t(size_t, len - written, musb_ec_packet);

		if (copy_from_user(data, buf + written, chunk)) {
			ret = -EFAULT;
			break;
		}
		raw_spin_lock_irqsave(&musb_io_lock, flags);
		ret = musb_ec_send(data, chunk);
		if (!ret || ret == -EAGAIN)
			musb_u2s_active_until = ktime_add_ms(ktime_get(), U2S_ACTIVE_MS);
		raw_spin_unlock_irqrestore(&musb_io_lock, flags);
		if (ret == -EAGAIN && !(file->f_flags & O_NONBLOCK)) {
			ret = wait_event_interruptible(musb_u2s_tx_wait,
					musb_u2s_events() & (EPOLLOUT | EPOLLERR | EPOLLHUP));
			if (!ret)
				continue;
		}
		if (ret)
			break;
		written += chunk;
	}
	mutex_unlock(&musb_u2s_write_lock);
	return written ? (ssize_t)written : ret;
}

static __poll_t musb_u2s_poll(struct file *file, poll_table *wait)
{
	poll_wait(file, &musb_u2s_rx_wait, wait);
	poll_wait(file, &musb_u2s_tx_wait, wait);
	return musb_u2s_events();
}

static const struct file_operations musb_u2s_fops = {
	.open = musb_u2s_open,
	.release = musb_u2s_close,
	.read = musb_u2s_read,
	.write = musb_u2s_write,
	.poll = musb_u2s_poll,
};

static struct miscdevice musb_u2s_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "u2s",
	.fops = &musb_u2s_fops,
	.mode = 0600,
};

static int __init musb_u2s_register(void)
{
	int ret = 0;

	if (!IS_ENABLED(CONFIG_USB_MUSB_U2S))
		return 0;

	mutex_lock(&musb_u2s_device_lock);
	if (musb_inherited && musb_rx_packet) {
		hrtimer_setup(&musb_u2s_timer, musb_u2s_service, CLOCK_MONOTONIC,
			      HRTIMER_MODE_REL);
		ret = misc_register(&musb_u2s_dev);
		musb_u2s_registered = !ret;
	}
	mutex_unlock(&musb_u2s_device_lock);
	return ret;
}
late_initcall(musb_u2s_register);

static unsigned int __init musb_u2s_take_rx(void __iomem *base)
{
	void __iomem *ep = base + SHARKLE_EP6_REGS;
	void __iomem *dma, *channel;
	unsigned int polls;
	unsigned int maxpacket;
	u32 pause, cfg;
	u16 csr;
	int ret = 0;

	maxpacket = readw(ep + MUSB_RXMAXP);
	csr = readw(ep + MUSB_RXCSR);
	if ((maxpacket != 64 && maxpacket != U2S_RX_MAX_PACKET) ||
	    (csr & MUSB_RXCSR_P_ISO))
		return 0;

	dma = early_ioremap(SHARKLE_MUSB_PA + SHARKLE_DMA_BANK, SZ_4K);
	if (!dma)
		return 0;
	channel = dma + SHARKLE_EP6_DMA;

	/* Abort the bootloader descriptor before it can write into reused RAM. */
	cfg = readl(channel + SHARKLE_DMA_CFG);
	if (cfg & SHARKLE_DMA_ENABLE) {
		pause = readl(channel + SHARKLE_DMA_PAUSE);
		writel(pause | SHARKLE_DMA_CLEAR, channel + SHARKLE_DMA_PAUSE);
	}

	/* Keep RXPKTRDY and the data toggle while switching the endpoint to PIO. */
	csr |= MUSB_RXCSR_P_WZC_BITS;
	csr &= ~(MUSB_RXCSR_AUTOCLEAR | MUSB_RXCSR_DMAENAB |
		 MUSB_RXCSR_DMAMODE | MUSB_RXCSR_CLRDATATOG | MUSB_RXCSR_FLUSHFIFO);
	writew(csr, ep + MUSB_RXCSR);

	if (cfg & SHARKLE_DMA_ENABLE) {
		for (polls = 0; polls < MUSB_EC_TX_POLLS; polls++) {
			pause = readl(channel + SHARKLE_DMA_PAUSE);
			if (pause & SHARKLE_DMA_CLEARED)
				break;
			cpu_relax();
		}
		if (polls == MUSB_EC_TX_POLLS)
			ret = -ETIMEDOUT;
	}
	if (!ret) {
		writel(0, channel + SHARKLE_DMA_CFG);
		writel(0, channel + SHARKLE_DMA_LIST);
		writel(0, channel + SHARKLE_DMA_ADDR);
		writel(SHARKLE_DMA_ACK_INTR, channel + SHARKLE_DMA_INTR);
		writel(0, channel + SHARKLE_DMA_PAUSE);
	}
	early_iounmap(dma, SZ_4K);
	return ret ? 0 : maxpacket;
}

static struct console musb_early_console = {
	.name	= "musbec",
	.write	= musb_ec_write,
	.flags	= CON_PRINTBUFFER | CON_BOOT | CON_ENABLED,
	.index	= 0,
};

void __init musb_earlycon_init(void)
{
	void __iomem *ahb = (void __iomem *)__fix_to_virt(FIX_MUSB_EARLYCON_AHB);
	void __iomem *base = (void __iomem *)__fix_to_virt(FIX_MUSB_EARLYCON);
	void __iomem *ep = base + SHARKLE_EP5_REGS;
	void __iomem *gates = NULL;
	u16 maxpacket, csr;

	if (!of_flat_dt_is_compatible(of_get_flat_dt_root(), "sprd,sp9832e-1h10"))
		return;

	set_fixmap_io(FIX_MUSB_EARLYCON_AHB, SHARKLE_AP_AHB_PA);
	if (!(readl(ahb) & SHARKLE_OTG_EB)) {
		/* The bootloader can gate the bus clock immediately before handoff. */
		gates = early_ioremap(SHARKLE_AP_AHB_PA, SHARKLE_AHB_SIZE);
		if (!gates)
			return;
		writel(SHARKLE_OTG_EB, gates + SHARKLE_OTG_SET);
		if (!(readl(ahb) & SHARKLE_OTG_EB))
			goto release_clock;
	}

	set_fixmap_io(FIX_MUSB_EARLYCON, SHARKLE_MUSB_PA);
	if (!(readb(base + MUSB_POWER) & MUSB_POWER_SOFTCONN) ||
	    (readb(base + MUSB_DEVCTL) & MUSB_DEVCTL_HM) ||
	    !readb(base + MUSB_FADDR))
		goto release_clock;

	maxpacket = readw(ep + MUSB_TXMAXP);
	csr = readw(ep + MUSB_TXCSR);
	if ((maxpacket != 64 && maxpacket != 512) ||
	    !(csr & MUSB_TXCSR_MODE) || (csr & MUSB_TXCSR_P_ISO))
		goto release_clock;

	/* Clear DMAENAB before DMAMODE, as required by the controller. */
	if (csr & (MUSB_TXCSR_AUTOSET | MUSB_TXCSR_DMAENAB)) {
		csr &= ~(MUSB_TXCSR_AUTOSET | MUSB_TXCSR_DMAENAB);
		writew(csr | MUSB_TXCSR_P_WZC_BITS, ep + MUSB_TXCSR);
		csr = readw(ep + MUSB_TXCSR);
	}
	if (csr & MUSB_TXCSR_DMAMODE)
		writew((csr & ~MUSB_TXCSR_DMAMODE) | MUSB_TXCSR_P_WZC_BITS,
		       ep + MUSB_TXCSR);

	/* A short packet lets the host's bulk read complete at either speed. */
	musb_ec_packet = min_t(unsigned int, 64, maxpacket - 1);
	musb_rx_packet = musb_u2s_take_rx(base);
	musb_inherited = true;
	register_console(&musb_early_console);
	if (!musb_rx_packet)
		pr_warn("musbec: EP6 RX takeover failed\n");
	musb_console_registered = true;
	if (gates)
		early_iounmap(gates, SHARKLE_AHB_SIZE);
	return;

release_clock:
	if (gates) {
		writel(SHARKLE_OTG_EB, gates + SHARKLE_OTG_CLR);
		early_iounmap(gates, SHARKLE_AHB_SIZE);
	}
}

void musb_earlycon_release_phy(phys_addr_t phy_base)
{
	unsigned long flags;

	if (phy_base != SHARKLE_AP_AHB_PA)
		return;

	mutex_lock(&musb_u2s_device_lock);
	/* Stop all inherited endpoint I/O before the native PHY changes state. */
	raw_spin_lock_irqsave(&musb_io_lock, flags);
	musb_inherited = false;
	raw_spin_unlock_irqrestore(&musb_io_lock, flags);

	if (musb_console_registered) {
		unregister_console(&musb_early_console);
		musb_console_registered = false;
	}
	if (musb_u2s_registered) {
		misc_deregister(&musb_u2s_dev);
		musb_u2s_registered = false;
		mutex_lock(&musb_u2s_open_lock);
		hrtimer_cancel(&musb_u2s_timer);
		mutex_unlock(&musb_u2s_open_lock);
	}
	wake_up_interruptible_poll(&musb_u2s_rx_wait, EPOLLERR | EPOLLHUP);
	wake_up_interruptible_poll(&musb_u2s_tx_wait, EPOLLERR | EPOLLHUP);
	mutex_unlock(&musb_u2s_device_lock);
}
EXPORT_SYMBOL_GPL(musb_earlycon_release_phy);
