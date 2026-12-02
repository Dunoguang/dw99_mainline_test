 /**
  * musb-sprd.c - Spreadtrum MUSB Specific Glue layer
  *
  * Copyright (c) 2016 Spreadtrum Co., Ltd.
  * http://www.spreadtrum.com
  *
  * This program is free software: you can redistribute it and/or modify
  * it under the terms of the GNU General Public License version 2 of
  * the License as published by the Free Software Foundation.
  *
  * This program is distributed in the hope that it will be useful,
  * but WITHOUT ANY WARRANTY; without even the implied warranty of
  * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  * GNU General Public License for more details.
  */

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/of_platform.h>
#include <linux/prefetch.h>
#include <linux/platform_device.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/usb.h>
#include <linux/usb/otg.h>
#include <linux/usb/phy.h>
#include <linux/usb/sprd_usb.h>
#include <linux/usb/charger.h>
#include <linux/sprd_battery_common.h>
#include <linux/usb/usb_phy_generic.h>
#include <linux/wakelock.h>
#include <linux/gpio.h>
#include <linux/gpio/legacy.h>
#include <linux/wait.h>

#include "musb_core.h"
#include "sprd_musbhsdma.h"

#define TA_WAIT_BCON(m) max_t(int, (m)->a_wait_bcon, OTG_TIME_A_WAIT_BCON)

#define DRIVER_DESC "Inventra Dual-Role USB Controller Driver"
#define MUSB_VERSION "6.0"
#define DRIVER_INFO DRIVER_DESC ", v" MUSB_VERSION

MODULE_DESCRIPTION(DRIVER_INFO);
MODULE_LICENSE("GPL");

#define MUSB_RECOVER_TIMEOUT 100
struct sprd_glue {
	struct device		*dev;
	struct platform_device		*musb;
	void __iomem		*base;
	int		irq;
	struct clk		*clk;
	struct phy		*phy;
	struct usb_phy		*xceiv;
	const char		*cable_detect;

	bool			hibernate_en;
	bool			pwr_collapse;
	bool			pwr_collapse_por;

	bool			peripheral_only;
	enum usb_dr_mode		dr_mode;
	enum usb_dr_mode		wq_mode;
	uint32_t		ref_clk_rate;
	int		gpio_device;
	int		gpio_host;
	int		gpio_otg;
	int		vbus_irq;
	int		usbid_irq;
	spinlock_t		lock;
	struct wake_lock		wake_lock;
	struct work_struct		work;
	struct delayed_work		recover_work;
	struct extcon_dev		*extcon;
	struct notifier_block		hot_plug_nb;

	bool		bus_active;
	bool		vbus_active;
	bool		charging_mode;
	bool		stopping;
	bool		vbus_gpio_claimed;
	int		host_disabled;
	int		musb_work_running;
};

static int boot_charging;

static u64 sprd_device_dma_mask = DMA_BIT_MASK(BITS_PER_LONG);

static inline struct musb *dev_to_musb_sprd(struct device *dev)
{
	return dev_get_drvdata(dev);
}

static void musb_reset_fifo_2_default(struct musb *musb, u8 epnum, u8 is_tx)
{
	void __iomem *musb_base = musb->mregs;
	struct musb_hw_ep	*hw_ep = musb->endpoints + epnum;
	u8 index_bk = 0;

	if ((musb->dyn_fifo == 0) || (!hw_ep))
		return;

	index_bk = musb_readb(musb_base, MUSB_INDEX);
	musb_writeb(musb_base, MUSB_INDEX, epnum);
	if (is_tx) {
		musb_writeb(musb_base, MUSB_TXFIFOSZ,
			musb->context.index_regs[epnum].txfifosz);
		musb_writew(musb_base, MUSB_TXFIFOADD,
			musb->context.index_regs[epnum].txfifoadd);
		hw_ep->tx_double_buffered =
			!!(musb->context.index_regs[epnum].txfifosz
				& MUSB_FIFOSZ_DPB);
	} else {
		musb_writeb(musb_base, MUSB_RXFIFOSZ,
			musb->context.index_regs[epnum].rxfifosz);
		musb_writew(musb_base, MUSB_RXFIFOADD,
			musb->context.index_regs[epnum].rxfifoadd);
		hw_ep->rx_double_buffered =
			!!(musb->context.index_regs[epnum].rxfifosz
				& MUSB_FIFOSZ_DPB);
	}

	musb_writeb(musb_base, MUSB_INDEX, index_bk);
}

static void musb_reset_all_fifo_2_default(struct musb *musb)
{
	int i;

	for (i = 0; i < musb->config->num_eps; ++i) {
		musb_reset_fifo_2_default(musb, i, 0);
		musb_reset_fifo_2_default(musb, i, 1);
	}
}

static void sprd_musb_enable(struct musb *musb)
{
	struct sprd_glue *glue = dev_get_drvdata(musb->controller->parent);
	u8 pwr;
	u8 otgextcsr;
	u8 devctl = musb_readb(musb->mregs, MUSB_DEVCTL);

	/* soft connect */
	if (glue->dr_mode == USB_DR_MODE_HOST) {
		devctl |= MUSB_DEVCTL_SESSION;
		musb_writeb(musb->mregs, MUSB_DEVCTL, devctl);
		otgextcsr = musb_readb(musb->mregs, MUSB_OTG_EXT_CSR);
		otgextcsr |= MUSB_HOST_FORCE_EN;
		musb_writeb(musb->mregs, MUSB_OTG_EXT_CSR, otgextcsr);
		dev_info(glue->dev, "sprd_musb_enable:HOST ENABLE %02x\n",
			devctl);
		musb->context.devctl = devctl;
	} else {
		pwr = musb_readb(musb->mregs, MUSB_POWER);
		if (musb->gadget_driver && !is_host_active(musb)) {
			pwr |= MUSB_POWER_SOFTCONN;
			glue->bus_active = true;
			dev_info(glue->dev, "sprd_musb_enable:MUSB_POWER_SOFTCONN\n");
		} else {
			pwr &= ~MUSB_POWER_SOFTCONN;
			dev_info(glue->dev, "sprd_musb_enable:MUSB_POWER_SOFTDISCONN\n");
			glue->bus_active = false;
		}
		musb_writeb(musb->mregs, MUSB_POWER, pwr);
	}
	musb_reset_all_fifo_2_default(musb);
}

static void sprd_musb_disable(struct musb *musb)
{
	struct sprd_glue *glue = dev_get_drvdata(musb->controller->parent);

    /*for test mode plug out/plug in*/
	musb_writeb(musb->mregs, MUSB_TESTMODE, 0x0);
	glue->bus_active = false;
}

static irqreturn_t sprd_musb_interrupt(int irq, void *__hci)
{
	irqreturn_t     retval = IRQ_NONE;
	struct musb     *musb = __hci;
	struct sprd_glue *glue = dev_get_drvdata(musb->controller->parent);
	u32 reg_dma;
	u16 mask16;
	u8  mask8;

	spin_lock(&musb->lock);

	if (!__clk_is_enabled(glue->clk)) {
		spin_unlock(&musb->lock);
		dev_err(musb->controller,
			"interrupt after close otg eb!\n");
		return retval;
	}

	mask8 = musb_readb(musb->mregs, MUSB_INTRUSBE);
	musb->int_usb = musb_readb(musb->mregs, MUSB_INTRUSB) & mask8;

	mask16 = musb_readw(musb->mregs, MUSB_INTRTXE);
	musb->int_tx = musb_readw(musb->mregs, MUSB_INTRTX) & mask16;

	mask16 = musb_readw(musb->mregs, MUSB_INTRRXE);
	musb->int_rx = musb_readw(musb->mregs, MUSB_INTRRX) & mask16;

	reg_dma = musb_readl(musb->mregs, MUSB_DMA_INTR_MASK_STATUS);

	dev_dbg(musb->controller, "sprd_musb_interrupt usb%04x tx%04x rx%04x dma%x\n",
			musb->int_usb, musb->int_tx, musb->int_rx, reg_dma);


	if (musb->int_usb || musb->int_tx || musb->int_rx)
		retval = musb_interrupt(musb);

	if (reg_dma)
		retval = sprd_dma_interrupt(musb, reg_dma);

	spin_unlock(&musb->lock);

	return retval;
}

static int sprd_musb_init(struct musb *musb)
{
	struct sprd_glue *glue = dev_get_drvdata(musb->controller->parent);

	/* Peripheral ports get cable events from the VBUS IRQ. */
	if (!glue->peripheral_only && glue->hot_plug_nb.notifier_call)
		register_ext_notifier(&glue->hot_plug_nb);

	musb->phy = glue->phy;
	musb->xceiv = glue->xceiv;
	sprd_musb_enable(musb);

	musb->isr = sprd_musb_interrupt;

	return 0;
}

static int sprd_musb_exit(struct musb *musb)
{
	struct sprd_glue *glue = dev_get_drvdata(musb->controller->parent);

	dev_info(glue->dev, "sprd_musb_exit!\n");

	if (glue->usbid_irq >= 0)
		disable_irq_nosync(glue->usbid_irq);
	if (glue->vbus_irq >= 0)
		disable_irq_nosync(glue->vbus_irq);
	if (!glue->peripheral_only && glue->hot_plug_nb.notifier_call)
		unregister_ext_notifier(&glue->hot_plug_nb);

	return 0;
}

static void sprd_musb_set_vbus(struct musb *musb, int is_on)
{
	struct usb_otg *otg = musb->xceiv->otg;
	u8 devctl;
	unsigned long timeout = 0;

	devctl = musb_readb(musb->mregs, MUSB_DEVCTL);

	if (is_on) {
		if (musb->xceiv->otg->state == OTG_STATE_A_IDLE) {
			/* start the session */
			devctl |= MUSB_DEVCTL_SESSION;
			musb_writeb(musb->mregs, MUSB_DEVCTL, devctl);
			/*
			 * Wait for the musb to set as A
			 * device to enable the VBUS
			 */
			while (musb_readb(musb->mregs, MUSB_DEVCTL) &
					 MUSB_DEVCTL_BDEVICE) {
				if (++timeout > 1000) {
					dev_err(musb->controller,
					"configured as A device timeout");
					break;
				}
			}

			otg_set_vbus(otg, 1);
		} else {
			musb->is_active = 1;
			otg->default_a = 1;
			musb->xceiv->otg->state = OTG_STATE_A_WAIT_VRISE;
			devctl |= MUSB_DEVCTL_SESSION;
		}
	} else {
		musb->is_active = 0;

		/* NOTE:  we're skipping A_WAIT_VFALL -> A_IDLE and
		 * jumping right to B_IDLE...
		 */

		otg->default_a = 0;
		musb->xceiv->otg->state = OTG_STATE_B_IDLE;
		devctl &= ~MUSB_DEVCTL_SESSION;

		MUSB_DEV_MODE(musb);
	}
	musb_writeb(musb->mregs, MUSB_DEVCTL, devctl);

	dev_dbg(musb->controller, "VBUS %s, devctl %02x\n",
		usb_otg_state_string(musb->xceiv->otg->state),
		musb_readb(musb->mregs, MUSB_DEVCTL));
}

static void sprd_musb_try_idle(struct musb *musb, unsigned long timeout)
{
	u8 otgextcsr;
	u16 txcsr;
	u32 i;
	void __iomem *mbase = musb->mregs;
	u32 csr;

	if (musb->xceiv->otg->state == OTG_STATE_A_WAIT_BCON) {
		for (i = 1; i < musb->nr_endpoints; i++) {
			csr = musb_readl(mbase, MUSB_DMA_CHN_INTR(i));
			csr |= CHN_CLEAR_INT_EN;
			musb_writel(mbase, MUSB_DMA_CHN_INTR(i), csr);

			csr = musb_readl(mbase, MUSB_DMA_CHN_PAUSE(i));
			csr |= CHN_CLR;
			musb_writel(mbase, MUSB_DMA_CHN_PAUSE(i), csr);
		}

		otgextcsr = musb_readb(musb->mregs, MUSB_OTG_EXT_CSR);
		otgextcsr |= MUSB_CLEAR_TXBUFF | MUSB_CLEAR_RXBUFF;
		musb_writeb(musb->mregs, MUSB_OTG_EXT_CSR, otgextcsr);

		for (i = 0; i < musb->nr_endpoints; i++) {
			struct musb_hw_ep *hw_ep = musb->endpoints + i;

			txcsr = musb_readw(hw_ep->regs, MUSB_TXCSR);
			if (txcsr & MUSB_TXCSR_FIFONOTEMPTY) {
				txcsr |= MUSB_TXCSR_FLUSHFIFO;
				txcsr &= ~MUSB_TXCSR_TXPKTRDY;
				musb_writew(hw_ep->regs, MUSB_TXCSR, txcsr);
				musb_writew(hw_ep->regs, MUSB_TXCSR, txcsr);
				txcsr = musb_readw(hw_ep->regs, MUSB_TXCSR);
				txcsr &= ~(MUSB_TXCSR_AUTOSET
				| MUSB_TXCSR_DMAENAB
				| MUSB_TXCSR_DMAMODE
				| MUSB_TXCSR_H_RXSTALL
				| MUSB_TXCSR_H_NAKTIMEOUT
				| MUSB_TXCSR_H_ERROR
				| MUSB_TXCSR_TXPKTRDY);
				musb_writew(hw_ep->regs, MUSB_TXCSR, txcsr);
			}
		}
	}
}

static int sprd_musb_recover(struct musb *musb)
{
	struct sprd_glue *glue = dev_get_drvdata(musb->controller->parent);

	if (!READ_ONCE(glue->stopping) && is_host_active(musb))
		schedule_delayed_work(&glue->recover_work, msecs_to_jiffies(MUSB_RECOVER_TIMEOUT));
	return 0;
}

static const struct musb_platform_ops sprd_musb_ops = {
	.quirks = MUSB_DMA_SPRD,
	.init = sprd_musb_init,
	.exit = sprd_musb_exit,
	.enable = sprd_musb_enable,
	.disable = sprd_musb_disable,
	.dma_init = sprd_musb_dma_controller_create,
	.dma_exit = sprd_musb_dma_controller_destroy,
	.set_vbus = sprd_musb_set_vbus,
	.try_idle = sprd_musb_try_idle,
	.recover = sprd_musb_recover,
};

#define SPRD_MUSB_MAX_EP_NUM	16
#define SPRD_MUSB_RAM_BITS	13

static struct musb_fifo_cfg sprd_musb_mode_cfg[] = {
	MUSB_EP_FIFO_DOUBLE(1, FIFO_TX, 512),
	MUSB_EP_FIFO_DOUBLE(1, FIFO_RX, 512),
	MUSB_EP_FIFO_DOUBLE(2, FIFO_TX, 512),
	MUSB_EP_FIFO_DOUBLE(2, FIFO_RX, 512),
	MUSB_EP_FIFO_DOUBLE(3, FIFO_TX, 512),
	MUSB_EP_FIFO_DOUBLE(3, FIFO_RX, 512),
	MUSB_EP_FIFO_DOUBLE(4, FIFO_TX, 1024),
	MUSB_EP_FIFO_DOUBLE(4, FIFO_RX, 4096),
	MUSB_EP_FIFO_SINGLE(5, FIFO_TX, 512),
	MUSB_EP_FIFO_SINGLE(5, FIFO_RX, 512),
	MUSB_EP_FIFO_DOUBLE(6, FIFO_TX, 512),
	MUSB_EP_FIFO_DOUBLE(6, FIFO_RX, 512),
	MUSB_EP_FIFO_DOUBLE(7, FIFO_TX, 512),
	MUSB_EP_FIFO_DOUBLE(7, FIFO_RX, 512),
	MUSB_EP_FIFO_DOUBLE(8, FIFO_TX, 512),
	MUSB_EP_FIFO_DOUBLE(8, FIFO_RX, 512),
	MUSB_EP_FIFO_DOUBLE(9, FIFO_TX, 512),
	MUSB_EP_FIFO_DOUBLE(9, FIFO_RX, 512),
	MUSB_EP_FIFO_DOUBLE(10, FIFO_TX, 512),
	MUSB_EP_FIFO_DOUBLE(10, FIFO_RX, 512),
	MUSB_EP_FIFO_DOUBLE(11, FIFO_TX, 512),
	MUSB_EP_FIFO_DOUBLE(11, FIFO_RX, 512),
	MUSB_EP_FIFO_DOUBLE(12, FIFO_TX, 512),
	MUSB_EP_FIFO_DOUBLE(12, FIFO_RX, 512),
	MUSB_EP_FIFO_SINGLE(13, FIFO_TX, 64),
	MUSB_EP_FIFO_SINGLE(13, FIFO_RX, 64),
	MUSB_EP_FIFO_SINGLE(14, FIFO_TX, 64),
	MUSB_EP_FIFO_SINGLE(14, FIFO_RX, 64),
	MUSB_EP_FIFO_SINGLE(15, FIFO_TX, 64),
	MUSB_EP_FIFO_SINGLE(15, FIFO_RX, 64),
};

static struct musb_hdrc_config sprd_musb_hdrc_config = {
	.fifo_cfg = sprd_musb_mode_cfg,
	.fifo_cfg_size = ARRAY_SIZE(sprd_musb_mode_cfg),
	.multipoint = false,
	.dyn_fifo = true,
	.num_eps = SPRD_MUSB_MAX_EP_NUM,
	.ram_bits = SPRD_MUSB_RAM_BITS,
};

static int sprd_musb_ext_notifier(struct notifier_block *nb,
				unsigned long action, void *data)
{
	struct sprd_glue *glue = container_of(nb, struct sprd_glue,
							 hot_plug_nb);
	unsigned long flags;

	if (READ_ONCE(glue->stopping) || IS_ERR_OR_NULL(READ_ONCE(glue->musb)))
		return NOTIFY_DONE;

	switch (action) {
	case CABLE_STATUS_DEV_CONN:
		if (glue->vbus_irq != -1)
			return NOTIFY_DONE;
		spin_lock_irqsave(&glue->lock, flags);
		glue->vbus_active = true;
		glue->wq_mode = USB_DR_MODE_PERIPHERAL;
		spin_unlock_irqrestore(&glue->lock, flags);
		break;
	case CABLE_STATUS_HOST_CONN:
		if ((glue->vbus_irq != -1) && (glue->vbus_active) &&
			(glue->dr_mode == USB_DR_MODE_PERIPHERAL))
			return NOTIFY_DONE;

		if (gpio_get_value_cansleep(glue->gpio_device) > 0)
			return NOTIFY_DONE;

		spin_lock_irqsave(&glue->lock, flags);
		glue->vbus_active = true;
		glue->wq_mode = USB_DR_MODE_HOST;
		spin_unlock_irqrestore(&glue->lock, flags);
		break;
	case CABLE_STATUS_DEV_DISCONN:
		if (glue->vbus_irq != -1)
			return NOTIFY_DONE;
		spin_lock_irqsave(&glue->lock, flags);
		glue->vbus_active = false;
		glue->wq_mode = USB_DR_MODE_PERIPHERAL;
		spin_unlock_irqrestore(&glue->lock, flags);
		break;
	case CABLE_STATUS_HOST_DISCONN:
		if (glue->vbus_active == false)
			return NOTIFY_DONE;
		if (glue->dr_mode != USB_DR_MODE_HOST)
			return NOTIFY_DONE;
		spin_lock_irqsave(&glue->lock, flags);
		glue->vbus_active = false;
		glue->wq_mode = USB_DR_MODE_HOST;
		spin_unlock_irqrestore(&glue->lock, flags);
		break;
	default:
		/* Unknown actions */
		dev_err(glue->dev, "Unknown action 0x%lx\n", action);
		return NOTIFY_BAD;
	}

	schedule_work(&glue->work);

	return NOTIFY_DONE;
}

static irqreturn_t musb_sprd_usbid_handler(int irq, void *dev_id)
{
	struct sprd_glue *glue = (struct sprd_glue *)dev_id;
	int value;

	if (READ_ONCE(glue->stopping))
		return IRQ_HANDLED;

	value = !!gpio_get_value(glue->gpio_host);
	dev_info(glue->dev, "%s called usb_id = %d\n", __func__, value);
	value = !value;
	irq_set_irq_type(irq,
		value ? IRQ_TYPE_LEVEL_HIGH : IRQ_TYPE_LEVEL_LOW);

	glue->vbus_active = value;
	glue->wq_mode = USB_DR_MODE_HOST;

	schedule_work(&glue->work);

	return IRQ_HANDLED;
}

static int musb_sprd_resume_child(struct device *dev, void *data)
{
	int ret;

	ret = pm_runtime_resume_and_get(dev);
	if (ret) {
		dev_err(dev, "musb child device enters resume failed!!!\n");
		return ret;
	}

	return 0;
}

static int musb_sprd_suspend_child(struct device *dev, void *data)
{
	int ret, cnt = 100;

	ret = pm_runtime_put_sync(dev);
	if (ret < 0) {
		dev_err(dev, "enters suspend failed, ret = %d\n", ret);
		return ret;
	}

	while (!pm_runtime_suspended(dev) && --cnt > 0)
		msleep(500);

	if (cnt <= 0) {
		dev_err(dev, "musb child device enters suspend failed!!!\n");
		return -EAGAIN;
	}

	return 0;
}

static bool musb_sprd_is_connect_host(struct musb *musb)
{
#ifdef CONFIG_USB_CHARGER
	struct usb_charger *uchger = READ_ONCE(musb->g.charger);
	enum usb_charger_type (*detect_type)(struct usb_charger *);
	enum usb_charger_type type;

	if (!uchger)
		return true;
	detect_type = READ_ONCE(uchger->get_charger_type);
	if (!detect_type)
		return true;
	type = detect_type(uchger);
	return type == SDP_TYPE || type == CDP_TYPE;
#else
	return true;
#endif
}

static __init int musb_sprd_charger_mode(char *str)
{
	if (strcmp(str, "charger"))
		boot_charging = 0;
	else
		boot_charging = 1;

	return 0;
}
__setup("androidboot.mode=", musb_sprd_charger_mode);

static void musb_sprd_set_otg_en(struct sprd_glue *glue, int enable)
{
	if (gpio_is_valid(glue->gpio_otg)) {
		dev_dbg(glue->dev, "musb gpio_set_value  %d\n", enable);
		if (enable) {
			/*
			 * Two mode for ext IC:
			 * mode 1. set gpio_otg high for 0.25A
			 * mode 2. make a gpio_otg pulse high-low-high for 0.55A,
			 * mode 2 is the typical mode suggest by provider.
			 */
			gpio_set_value(glue->gpio_otg, 1);
			gpio_set_value(glue->gpio_otg, 0);
			gpio_set_value(glue->gpio_otg, 1);
		} else {
			gpio_set_value(glue->gpio_otg, 0);
		}
	} else {
		sprd_extic_otg_power(!!enable);
	}
}

static void sprd_musb_recover_work(struct work_struct *work)
{
	struct sprd_glue *glue = container_of(work,
				 struct sprd_glue, recover_work.work);
	struct musb *musb = platform_get_drvdata(glue->musb);

	dev_info(glue->dev, "try to recover musb controller\n");
	if (!glue->vbus_active || !is_host_active(musb))
		return;
	glue->vbus_active = 0;
	glue->wq_mode = USB_DR_MODE_HOST;
	schedule_work(&glue->work);
	msleep(300);
	glue->vbus_active = 1;
	glue->wq_mode = USB_DR_MODE_HOST;
	schedule_work(&glue->work);
}

static void sprd_musb_work(struct work_struct *work)
{
	struct sprd_glue *glue = container_of(work, struct sprd_glue, work);
	struct musb *musb = platform_get_drvdata(glue->musb);
	unsigned long flags;
	bool charging_only = false;
	int ret;
	int cnt = 100;

	if (READ_ONCE(glue->stopping) || !musb)
		return;
	if ((glue->musb_work_running == 0) &&
	    (glue->wq_mode == USB_DR_MODE_HOST)) {
		while (!READ_ONCE(glue->stopping) && !READ_ONCE(musb->gadget_driver))
			msleep(50);
		if (READ_ONCE(glue->stopping))
			return;
		msleep(50);
	}
	glue->musb_work_running = 1;
	glue->dr_mode = glue->wq_mode;
	dev_dbg(glue->dev, "%s enter: vbus = %d mode = %d\n",
			__func__, glue->vbus_active, glue->dr_mode);

	if (glue->vbus_irq >= 0)
		disable_irq_nosync(glue->vbus_irq);
	if (glue->vbus_active) {
		if (glue->dr_mode == USB_DR_MODE_PERIPHERAL)
			usb_gadget_set_state(&musb->g, USB_STATE_ATTACHED);

		musb->context.testmode = 0;
		musb->test_mode_nr = 0;
		musb->test_mode = false;
		/*
		* If the charger type is not SDP or CDP type, it does
		* not need to resume the device, just charging.
		*/
		if ((glue->dr_mode == USB_DR_MODE_PERIPHERAL &&
			!musb_sprd_is_connect_host(musb)) || boot_charging) {
			spin_lock_irqsave(&glue->lock, flags);
			glue->charging_mode = true;
			spin_unlock_irqrestore(&glue->lock, flags);

			dev_info(glue->dev,
			 "Don't need resume musb device in charging mode!\n");
			goto end;
		}
		cnt = 100;
		while (!READ_ONCE(glue->stopping) && !pm_runtime_suspended(glue->dev)
			&& (--cnt > 0))
			msleep(200);
		if (READ_ONCE(glue->stopping))
			goto end;

		if (cnt <= 0) {
			dev_err(glue->dev,
			"Wait for musb core enter suspend failed!\n");
			goto end;
		}

		if (glue->dr_mode == USB_DR_MODE_HOST)
			MUSB_HST_MODE(musb);

		ret = pm_runtime_resume_and_get(glue->dev);
		if (ret) {
			spin_lock_irqsave(&glue->lock, flags);
			glue->dr_mode = USB_DR_MODE_UNKNOWN;
			spin_unlock_irqrestore(&glue->lock, flags);
			dev_err(glue->dev, "Resume sprd_musb device failed!\n");
			goto end;
		}

		if (glue->dr_mode == USB_DR_MODE_HOST)
			musb_sprd_set_otg_en(glue, 1);

		ret = device_for_each_child(glue->dev, NULL,
			musb_sprd_resume_child);
		if (ret) {
			pm_runtime_put_sync(glue->dev);
			spin_lock_irqsave(&glue->lock, flags);
			glue->dr_mode = USB_DR_MODE_UNKNOWN;
			spin_unlock_irqrestore(&glue->lock, flags);
			dev_err(glue->dev, "Resume sprd_musb core failed!\n");
			goto end;
		}

		/*
		* We have resumed the dwc3 device to do enumeration,
		*  thus clear the charging mode flag.
		 */
		spin_lock_irqsave(&glue->lock, flags);
		glue->charging_mode = false;
		spin_unlock_irqrestore(&glue->lock, flags);

		if (!charging_only)
			wake_lock(&glue->wake_lock);

		dev_info(glue->dev, "is running as %s\n",
			glue->dr_mode == USB_DR_MODE_HOST ? "HOST" : "DEVICE");
		goto end;
	} else {
		spin_lock_irqsave(&glue->lock, flags);
		charging_only = glue->charging_mode;
		spin_unlock_irqrestore(&glue->lock, flags);
		usb_gadget_set_state(&musb->g, USB_STATE_NOTATTACHED);
		if (charging_only || pm_runtime_suspended(glue->dev)) {
			dev_info(glue->dev,
					"musb device had been in suspend status!\n");
			goto end;
		}
		if (glue->dr_mode == USB_DR_MODE_PERIPHERAL) {
			u8 devctl = musb_readb(musb->mregs, MUSB_DEVCTL);

			musb_writeb(musb->mregs, MUSB_DEVCTL,
				devctl & ~MUSB_DEVCTL_SESSION);
		}

		if (glue->dr_mode == USB_DR_MODE_HOST)
			musb_sprd_set_otg_en(glue, 0);

		ret = device_for_each_child(glue->dev, NULL,
					musb_sprd_suspend_child);
		if (ret) {
			dev_err(glue->dev, "musb core suspend failed!\n");
			goto end;
		}

		MUSB_DEV_MODE(musb);
		ret = pm_runtime_put_sync(glue->dev);
		if (ret < 0) {
			dev_err(glue->dev, "musb sprd suspend failed!\n");
			goto end;
		}

		spin_lock_irqsave(&glue->lock, flags);
		glue->dr_mode = USB_DR_MODE_UNKNOWN;
		glue->charging_mode = false;
		musb->xceiv->otg->default_a = 0;
		musb->xceiv->otg->state = OTG_STATE_B_IDLE;
		spin_unlock_irqrestore(&glue->lock, flags);
		if (!charging_only)
			wake_unlock(&glue->wake_lock);

		dev_info(glue->dev, "is shut down\n");
		goto end;
	}
end:
	if (glue->vbus_irq >= 0)
		enable_irq(glue->vbus_irq);
}

static irqreturn_t musb_sprd_vbus_handler(int irq, void *dev_id)
{
	struct sprd_glue *glue = (struct sprd_glue *)dev_id;
	struct musb *musb = platform_get_drvdata(glue->musb);
	int value;

	if (READ_ONCE(glue->stopping) || !musb)
		return IRQ_HANDLED;

	value = gpio_get_value_cansleep(glue->gpio_device);
	if (value < 0)
		return IRQ_HANDLED;
	dev_info(glue->dev, "%s called vbus = %d\n", __func__, value);
	irq_set_irq_type(irq,
		value ? IRQ_TYPE_LEVEL_LOW : IRQ_TYPE_LEVEL_HIGH);

	if (glue->vbus_active == value)
		return IRQ_HANDLED;
	else if (value)
		glue->wq_mode = USB_DR_MODE_PERIPHERAL;
	else if (glue->dr_mode != USB_DR_MODE_PERIPHERAL) {

		dev_info(glue->dev, "%s ignore the vbus event\n", __func__);
		return IRQ_HANDLED;
	}
	glue->vbus_active = value;

	MUSB_DEV_MODE(musb);
	schedule_work(&glue->work);

	return IRQ_HANDLED;
}

static int musb_sprd_config_usbid_int(struct sprd_glue *glue)
{
	int irq, ret;
	int value;

	ret = gpio_request(glue->gpio_host, "musb usb_id detect");
	if (ret < 0)
		return ret;

	ret = gpio_direction_input(glue->gpio_host);
	if (ret < 0)
		goto err;

	irq = gpio_to_irq(glue->gpio_host);
	if (irq < 0) {
		ret = irq;
		goto err;
	}

	ret = irq_set_irq_type(irq, IRQ_TYPE_LEVEL_LOW);
	if (ret < 0)
		goto err;

	ret = devm_request_threaded_irq(glue->dev, irq,
			NULL, musb_sprd_usbid_handler,
			IRQF_SHARED | IRQF_NO_SUSPEND | IRQF_ONESHOT,
			"musb usb_id dectect irq", glue);
	value = !!gpio_get_value(glue->gpio_host);
	dev_info(glue->dev, "gpio_usb_id = %d\n", value);
	if (ret < 0)
		goto err;

	glue->usbid_irq = irq;

	return ret;
err:
	gpio_free(glue->gpio_host);

	return ret;
}

static int musb_sprd_config_vbus_int(struct sprd_glue *glue)
{
	int irq, ret;

	ret = gpio_request(glue->gpio_device, "musb vbus detect");
	if (ret && ret != -EBUSY)
		return ret;
	glue->vbus_gpio_claimed = !ret;

	ret = gpio_direction_input(glue->gpio_device);
	if (ret < 0)
		goto err;

	irq = gpio_to_irq(glue->gpio_device);
	if (irq < 0) {
		ret = irq;
		goto err;
	}

	ret = irq_set_irq_type(irq, IRQ_TYPE_LEVEL_HIGH);
	if (ret < 0)
		goto err;

	glue->vbus_irq = irq;
	ret = devm_request_threaded_irq(glue->dev, irq,
			NULL, musb_sprd_vbus_handler,
			IRQF_SHARED | IRQF_NO_SUSPEND | IRQF_ONESHOT,
			"musb vbus detect irq", glue);
	if (!ret)
		return 0;
	glue->vbus_irq = -1;
err:
	if (glue->vbus_gpio_claimed) {
		gpio_free(glue->gpio_device);
		glue->vbus_gpio_claimed = false;
	}
	return ret;
}

static int musb_sprd_otg_init(struct sprd_glue *glue)
{
	int ret;

	ret = gpio_request(glue->gpio_otg, "musb otg ext power detect");
	if (ret < 0) {
		dev_err(glue->dev, "musb request otg-gpio error \n");
		return ret;
	}
	ret = gpio_direction_output(glue->gpio_otg, 0);
	if (ret < 0)
		gpio_free(glue->gpio_otg);

	return ret;
}

/**
 * Store the hostvbus_status attribure.
 */
static ssize_t musb_hostvbus_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t size)
{
	struct sprd_glue *glue = dev_get_drvdata(dev);

	if (strncmp(buf, "off", 3) == 0) {
		glue->host_disabled &= ~(0x02);
		musb_sprd_set_otg_en(glue, 0);
	} else if (strncmp(buf, "on", 2) == 0) {
		glue->host_disabled |= 0x02;
		musb_sprd_set_otg_en(glue, 1);
	}

	return size;
}
DEVICE_ATTR(vbus_control, S_IWUSR, NULL, musb_hostvbus_store);

/**
 * Show / Store the hostenable attribure.
 */
static ssize_t musb_hostenable_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct sprd_glue *glue = dev_get_drvdata(dev);

	return sprintf(buf, "%s\n",
		((glue->host_disabled&0x01) ? "disabled" : "enabled"));
}

static ssize_t musb_hostenable_store(struct device *dev,
		struct device_attribute *attr,
		const char *buf, size_t count)
{
	struct sprd_glue *glue = dev_get_drvdata(dev);

	if (strncmp(buf, "disable", 7) == 0) {
		glue->host_disabled |= 1;
		disable_irq(glue->usbid_irq);
	} else if (strncmp(buf, "enable", 6) == 0) {
		glue->host_disabled &= ~(0x01);
		enable_irq(glue->usbid_irq);
	} else {
		return 0;
	}

	return count;
}

DEVICE_ATTR(host_enable, S_IRUGO | S_IWUSR, musb_hostenable_show,
	musb_hostenable_store);

static ssize_t musb_otgstatus_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct sprd_glue *glue = dev_get_drvdata(dev);
	int status;

	status = !!gpio_get_value(glue->gpio_host);
	return sprintf(buf, "%s\n", (status ? "high" : "low"));
}

/**
 * Store the otg_status attribure.
 */

DEVICE_ATTR(otg_status, S_IRUGO, musb_otgstatus_show, NULL);

static ssize_t maximum_speed_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct sprd_glue *glue = dev_get_drvdata(dev);
	struct musb *musb;

	if (!glue)
		return -EINVAL;

	musb = platform_get_drvdata(glue->musb);
	if (!musb)
		return -EINVAL;

	return sprintf(buf, "%s\n",
		usb_speed_string(musb->config->maximum_speed));
}

static ssize_t maximum_speed_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t size)
{
	struct sprd_glue *glue = dev_get_drvdata(dev);
	struct musb *musb;
	u32 max_speed;

	if (!glue)
		return -EINVAL;

	if (kstrtouint(buf, 0, &max_speed))
		return -EINVAL;

	if (max_speed > USB_SPEED_SUPER)
		return -EINVAL;

	musb = platform_get_drvdata(glue->musb);
	if (!musb)
		return -EINVAL;

	((struct musb_hdrc_config *)musb->config)->maximum_speed = max_speed;
	return size;
}
static DEVICE_ATTR_RW(maximum_speed);

static ssize_t current_speed_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct sprd_glue *glue = dev_get_drvdata(dev);
	struct musb *musb;

	if (!glue)
		return -EINVAL;

	musb = platform_get_drvdata(glue->musb);
	if (!musb)
		return -EINVAL;

	return sprintf(buf, "%s\n", usb_speed_string(musb->g.speed));
}
static DEVICE_ATTR_RO(current_speed);

static struct attribute *musb_sprd_attrs[] = {
	&dev_attr_maximum_speed.attr,
	&dev_attr_current_speed.attr,
	NULL
};
ATTRIBUTE_GROUPS(musb_sprd);

static void musb_sprd_stop_events(struct sprd_glue *glue)
{
	WRITE_ONCE(glue->stopping, true);
	if (glue->usbid_irq >= 0)
		synchronize_irq(glue->usbid_irq);
	if (glue->vbus_irq >= 0)
		synchronize_irq(glue->vbus_irq);
	cancel_work_sync(&glue->work);
	cancel_delayed_work_sync(&glue->recover_work);
	if (glue->usbid_irq >= 0) {
		devm_free_irq(glue->dev, glue->usbid_irq, glue);
		glue->usbid_irq = -1;
		gpio_free(glue->gpio_host);
	}
	if (glue->vbus_irq >= 0) {
		devm_free_irq(glue->dev, glue->vbus_irq, glue);
		glue->vbus_irq = -1;
	}
	if (glue->vbus_gpio_claimed)
		gpio_free(glue->gpio_device);
}

static int musb_sprd_port_mode(struct device *dev)
{
	enum usb_dr_mode mode = usb_get_dr_mode(dev);
	const char *legacy;

	if (mode == USB_DR_MODE_UNKNOWN &&
	    !of_property_read_string(dev->of_node, "dr-mode", &legacy)) {
		if (!strcmp(legacy, "peripheral"))
			mode = USB_DR_MODE_PERIPHERAL;
		else if (!strcmp(legacy, "host"))
			mode = USB_DR_MODE_HOST;
		else if (!strcmp(legacy, "otg"))
			mode = USB_DR_MODE_OTG;
	}

	switch (mode) {
	case USB_DR_MODE_PERIPHERAL:
		if (IS_ENABLED(CONFIG_USB_MUSB_GADGET) ||
		    IS_ENABLED(CONFIG_USB_MUSB_DUAL_ROLE))
			return MUSB_PORT_MODE_GADGET;
		break;
	case USB_DR_MODE_HOST:
		if (IS_ENABLED(CONFIG_USB_MUSB_HOST) ||
		    IS_ENABLED(CONFIG_USB_MUSB_DUAL_ROLE))
			return MUSB_PORT_MODE_HOST;
		break;
	case USB_DR_MODE_OTG:
		if (IS_ENABLED(CONFIG_USB_MUSB_DUAL_ROLE))
			return MUSB_PORT_MODE_DUAL_ROLE;
		break;
	case USB_DR_MODE_UNKNOWN:
		if (IS_ENABLED(CONFIG_USB_MUSB_GADGET))
			return MUSB_PORT_MODE_GADGET;
		if (IS_ENABLED(CONFIG_USB_MUSB_HOST))
			return MUSB_PORT_MODE_HOST;
		if (IS_ENABLED(CONFIG_USB_MUSB_DUAL_ROLE))
			return MUSB_PORT_MODE_DUAL_ROLE;
		break;
	}

	return -EINVAL;
}

static int musb_sprd_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *node = pdev->dev.of_node;
	struct musb_hdrc_platform_data pdata;
	struct platform_device_info pinfo;
	struct resource resources[2];
	const struct resource *mem;
	struct sprd_glue *glue;
	struct musb *musb;
	bool core_clock_enabled = true;
	int irq, ret;

	mem = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!mem)
		return dev_err_probe(dev, -ENODEV, "missing MUSB registers\n");
	irq = platform_get_irq_byname(pdev, "mc");
	if (irq < 0)
		return irq;

	/* OF no longer puts IRQs in the parent's resource table. */
	resources[0] = *mem;
	resources[1] = (struct resource) DEFINE_RES_IRQ_NAMED(irq, "mc");

	glue = devm_kzalloc(&pdev->dev, sizeof(*glue), GFP_KERNEL);
	if (!glue)
		return -ENOMEM;

	ret = musb_sprd_port_mode(dev);
	if (ret < 0)
		return dev_err_probe(dev, ret, "unsupported MUSB port mode\n");
	memset(&pdata, 0, sizeof(pdata));
	pdata.mode = ret;
	glue->peripheral_only = pdata.mode == MUSB_PORT_MODE_GADGET;

	dev_info(dev, "musb probe mode=%d\n", pdata.mode);

	ret = of_property_read_string(node, "sprd,cable-detection-method",
			&glue->cable_detect);
	if (ret) {
		dev_err(dev, "fail to get cable detection method\n");
		return ret;
	}
	dev_info(dev, "musb cable detection method is %s\n",
		glue->cable_detect);

	glue->clk = devm_clk_get(dev, "core_clk");
	if (IS_ERR(glue->clk))
		return dev_err_probe(dev, PTR_ERR(glue->clk), "failed to get core clock\n");
	glue->xceiv = devm_usb_get_phy_by_phandle(dev, "usb-phy", 0);
	if (IS_ERR(glue->xceiv))
		return dev_err_probe(dev, PTR_ERR(glue->xceiv), "failed to get USB PHY\n");
	ret = clk_prepare_enable(glue->clk);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable core clock\n");

	wake_lock_init(&glue->wake_lock, WAKE_LOCK_SUSPEND, "musb-sprd");
	spin_lock_init(&glue->lock);
	INIT_WORK(&glue->work, sprd_musb_work);
	INIT_DELAYED_WORK(&glue->recover_work, sprd_musb_recover_work);

	/*  GPIOs now */
	glue->gpio_host = -1;
	glue->gpio_device =  -1;
	glue->gpio_otg = -1;
	glue->vbus_irq = -1;
	glue->usbid_irq = -1;
	glue->dev = dev;

	if (!strcmp(glue->cable_detect, "typec")) {
		glue->hot_plug_nb.notifier_call = sprd_musb_ext_notifier;
		glue->hot_plug_nb.priority = 0;
	}

	glue->gpio_device =  of_get_named_gpio(node, "sprd,vbus-gpios", 0);
	if (glue->gpio_device < 0) {
		ret = dev_err_probe(dev, glue->gpio_device, "failed to get VBUS GPIO\n");
		goto disable_clock;
	}
	glue->gpio_otg = of_get_named_gpio(node, "sprd,otg-gpios", 0);

	platform_set_drvdata(pdev, glue);

	pdata.platform_ops = &sprd_musb_ops;
	pdata.config = &sprd_musb_hdrc_config;
	memset(&pinfo, 0, sizeof(pinfo));
	pinfo.name = "musb-hdrc";
	pinfo.id = PLATFORM_DEVID_AUTO;
	pinfo.parent = &pdev->dev;
	pinfo.res = resources;
	pinfo.num_res = ARRAY_SIZE(resources);
	pinfo.data = &pdata;
	pinfo.size_data = sizeof(pdata);
	pinfo.dma_mask = sprd_device_dma_mask;

	glue->musb = platform_device_register_full(&pinfo);
	if (IS_ERR(glue->musb)) {
		ret = PTR_ERR(glue->musb);
		goto disable_clock;
	}
	device_lock(&glue->musb->dev);
	musb = device_is_bound(&glue->musb->dev) ? platform_get_drvdata(glue->musb) : NULL;
#ifdef CONFIG_USB_CHARGER
	if (musb && musb->g.charger)
		WRITE_ONCE(musb->g.charger->get_charger_type, sprdchg_charger_is_adapter_for_usb);
#endif
	device_unlock(&glue->musb->dev);
	if (!musb) {
		ret = dev_err_probe(dev, -EPROBE_DEFER, "MUSB controller is not ready\n");
		goto unregister_musb;
	}

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	ret = musb_sprd_config_vbus_int(glue);
	if (ret) {
		dev_err(dev, "fail to config vbus-gpio\n");
		goto stop_events;
	}

	if (gpio_is_valid(glue->gpio_otg)) {
		ret = musb_sprd_otg_init(glue);
		if (ret < 0) {
			dev_err(dev, "fail to init gpio otg\n");
			goto stop_events;
		}
	} else {
		dev_info(dev, "not use gpio to detect otg");
		glue->gpio_otg = -1;
	}

	if (pdata.mode != MUSB_PORT_MODE_GADGET) {
		ret = of_get_named_gpio(node, "sprd,usb-id-gpios", 0);
		if (ret < 0) {
			dev_err(dev, "fail to get usb-id-gpio\n");
		} else {
			glue->gpio_host = ret;
			dev_info(dev, "usb-id-gpio = %d\n", ret);
			ret = musb_sprd_config_usbid_int(glue);
			if (ret < 0)
				dev_err(dev, "fail to config usb-id-gpio\n");
			else {
					device_create_file(dev,
						&dev_attr_vbus_control);
					device_create_file(dev,
						&dev_attr_host_enable);
					device_create_file(dev,
						&dev_attr_otg_status);
			}
		}
	}

	dev_info(dev, "VP19 USB: %s registered with IRQ %d\n",
		 dev_name(&glue->musb->dev), irq);
	ret = sysfs_create_groups(&glue->dev->kobj, musb_sprd_groups);
	if (ret)
		dev_warn(glue->dev, "failed to create musb attributes\n");

	return 0;

stop_events:
	musb_sprd_stop_events(glue);
	pm_runtime_disable(dev);
	core_clock_enabled = !pm_runtime_status_suspended(dev);
unregister_musb:
	platform_device_unregister(glue->musb);
disable_clock:
	wake_lock_destroy(&glue->wake_lock);
	if (core_clock_enabled)
		clk_disable_unprepare(glue->clk);
	return ret;
}

static void musb_sprd_remove(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct sprd_glue *glue = platform_get_drvdata(pdev);
	int pm_ret;

	if (glue->usbid_irq >= 0) {
		device_remove_file(dev, &dev_attr_vbus_control);
		device_remove_file(dev, &dev_attr_host_enable);
		device_remove_file(dev, &dev_attr_otg_status);
	}
	sysfs_remove_groups(&dev->kobj, musb_sprd_groups);
	musb_sprd_stop_events(glue);
	pm_ret = pm_runtime_resume_and_get(dev);
	pm_runtime_disable(dev);
	platform_device_unregister(glue->musb);
	if (!pm_runtime_status_suspended(dev))
		clk_disable_unprepare(glue->clk);
	if (pm_ret >= 0)
		pm_runtime_put_noidle(dev);
	if (gpio_is_valid(glue->gpio_otg))
		gpio_free(glue->gpio_otg);
	wake_lock_destroy(&glue->wake_lock);
}

static void musb_sprd_release_all_request(struct musb *musb)
{
	struct musb_ep *musb_ep_in;
	struct musb_ep *musb_ep_out;
	struct musb_hw_ep *endpoints;
	struct usb_ep *ep_in;
	struct usb_ep *ep_out;
	u32 i;

	for (i = 1; i < 16; i++) {
		endpoints = &musb->endpoints[i];
		if (!endpoints)
			continue;
		musb_ep_in = &endpoints->ep_in;
		if (musb_ep_in && musb_ep_in->dma) {
			ep_in = &musb_ep_in->end_point;
			usb_ep_disable(ep_in);
		}
		musb_ep_out = &endpoints->ep_out;
		if (musb_ep_out && musb_ep_out->dma) {
			ep_out = &musb_ep_out->end_point;
			usb_ep_disable(ep_out);
		}
	}
}

static void musb_sprd_disable_all_interrupts(struct musb *musb)
{
	void __iomem	*mbase = musb->mregs;
	u16	temp;
	u32	i;
	u32	intr;

	/* disable interrupts */
	musb_writeb(mbase, MUSB_INTRUSBE, 0);
	musb_writew(mbase, MUSB_INTRTXE, 0);
	musb_writew(mbase, MUSB_INTRRXE, 0);

	/*  flush pending interrupts */
	temp = musb_readb(mbase, MUSB_INTRUSB);
	temp = musb_readw(mbase, MUSB_INTRTX);
	temp = musb_readw(mbase, MUSB_INTRRX);

	/* disable dma interrupts */
	for (i = 1; i <= MUSB_DMA_CHANNELS; i++) {
		intr = musb_readl(mbase, MUSB_DMA_CHN_INTR(i));
		intr &= ~(CHN_LLIST_INT_EN | CHN_START_INT_EN |
			CHN_CLEAR_INT_EN | CHN_FRAG_INT_EN |
			CHN_BLK_INT_EN);
		musb_writel(mbase, MUSB_DMA_CHN_INTR(i), intr);
		if (i < 16)
			intr |= CHN_LLIST_INT_CLR | CHN_START_INT_CLR |
				CHN_FRAG_INT_CLR | CHN_BLK_INT_CLR;
		else
			intr |= CHN_LLIST_INT_CLR | CHN_START_INT_CLR |
				CHN_FRAG_INT_CLR | CHN_BLK_INT_CLR |
				CHN_USBRX_LAST_INT_CLR;
		musb_writel(mbase, MUSB_DMA_CHN_INTR(i), intr);
		musb_writel(mbase, MUSB_DMA_CHN_PAUSE(i), 0x0);
		musb_writel(mbase, MUSB_DMA_CHN_CFG(i), 0x0);
	}
}

static int musb_sprd_runtime_suspend(struct device *dev)
{
	struct sprd_glue *glue = dev_get_drvdata(dev);
	struct musb *musb = platform_get_drvdata(glue->musb);
	struct dma_controller *c = musb->dma_controller;
	struct sprd_musb_dma_controller *controller = container_of(c,
			struct sprd_musb_dma_controller, controller);
	int ret;

	if (glue->dr_mode == USB_DR_MODE_HOST)
		usb_phy_vbus_off(glue->xceiv);
	else
		musb_sprd_release_all_request(musb);

	if (glue->dr_mode == USB_DR_MODE_HOST) {
		ret = wait_event_timeout(controller->wait,
			(controller->used_channels == 0),
			msecs_to_jiffies(2000));
		if (ret == 0)
			dev_err(glue->dev, "wait for port suspend timeout!\n");
	}
	disable_irq(musb->nIrq);
	musb_sprd_disable_all_interrupts(musb);

	clk_disable_unprepare(glue->clk);

	usb_phy_shutdown(glue->xceiv);
	dev_info(dev, "enter into suspend mode\n");

	return 0;
}

static int musb_sprd_runtime_resume(struct device *dev)
{
	struct sprd_glue *glue = dev_get_drvdata(dev);
	struct musb *musb = platform_get_drvdata(glue->musb);

	clk_prepare_enable(glue->clk);

	usb_phy_init(glue->xceiv);
	if (glue->dr_mode == USB_DR_MODE_HOST) {
		usb_phy_vbus_on(glue->xceiv);
		sprd_musb_enable(musb);
	}
	enable_irq(musb->nIrq);

	dev_info(dev, "enter into resume mode\n");

	return 0;
}

static int musb_sprd_runtime_idle(struct device *dev)
{
	dev_info(dev, "enter into idle mode\n");
	return 0;
}

static const struct dev_pm_ops musb_sprd_pm_ops = {
	.runtime_suspend = musb_sprd_runtime_suspend,
	.runtime_resume = musb_sprd_runtime_resume,
	.runtime_idle = musb_sprd_runtime_idle,
};

static const struct of_device_id usb_ids[] = {
	{ .compatible = "sprd,usb" },
	{}
};

MODULE_DEVICE_TABLE(of, usb_ids);

static struct platform_driver musb_sprd_driver = {
	.driver = {
		.name = "musb-sprd",
		.pm = &musb_sprd_pm_ops,
		.of_match_table = usb_ids,
	},
	.probe = musb_sprd_probe,
	.remove = musb_sprd_remove,
};

module_platform_driver(musb_sprd_driver);
