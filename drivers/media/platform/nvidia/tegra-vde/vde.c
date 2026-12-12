// SPDX-License-Identifier: GPL-2.0+
/*
 * NVIDIA Tegra Video decoder driver
 *
 * Copyright (C) 2016-2017 Dmitry Osipenko <digetx@gmail.com>
 *
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-buf.h>
#include <linux/genalloc.h>
#include <linux/highmem.h>
#include <linux/interrupt.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/reset.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/uaccess.h>

#include <soc/tegra/common.h>
#include <soc/tegra/pmc.h>

#include "vde.h"

#define CREATE_TRACE_POINTS
#include "trace.h"

static bool vde_ppeprobe = true;
module_param_named(ppeprobe, vde_ppeprobe, bool, 0644);
MODULE_PARM_DESC(ppeprobe, "research: run the vendor T124 PPE/deblocking init once at probe");

static bool vde_iramzero = true;
module_param_named(iramzero, vde_iramzero, bool, 0644);
MODULE_PARM_DESC(iramzero, "research: zero the whole VDE IRAM pool at probe (clean state)");

static bool vde_avphalt = true;
module_param_named(avphalt, vde_avphalt, bool, 0644);
MODULE_PARM_DESC(avphalt, "research: halt the vendor AVP/COP at probe (flow stop, mailbox/vector clear)");

void tegra_vde_writel(struct tegra_vde *vde, u32 value,
		      void __iomem *base, u32 offset)
{
	trace_vde_writel(vde, base, offset, value);

	writel_relaxed(value, base + offset);
}

u32 tegra_vde_readl(struct tegra_vde *vde, void __iomem *base, u32 offset)
{
	u32 value = readl_relaxed(base + offset);

	trace_vde_readl(vde, base, offset, value);

	return value;
}

void tegra_vde_set_bits(struct tegra_vde *vde, u32 mask,
			void __iomem *base, u32 offset)
{
	u32 value = tegra_vde_readl(vde, base, offset);

	tegra_vde_writel(vde, value | mask, base, offset);
}

static int __tegra_vde_alloc_bo(struct tegra_vde *vde,
				struct tegra_vde_bo **ret_bo,
				enum dma_data_direction dma_dir,
				size_t size, bool want_vaddr)
{
	struct device *dev = vde->dev;
	struct tegra_vde_bo *bo;
	int err;

	bo = kzalloc_obj(*bo);
	if (!bo)
		return -ENOMEM;

	bo->vde = vde;
	bo->size = size;
	bo->dma_dir = dma_dir;
	bo->dma_attrs = DMA_ATTR_WRITE_COMBINE;

	if (!want_vaddr)
		bo->dma_attrs |= DMA_ATTR_NO_KERNEL_MAPPING;

	if (!vde->domain)
		bo->dma_attrs |= DMA_ATTR_FORCE_CONTIGUOUS;

	bo->dma_cookie = dma_alloc_attrs(dev, bo->size, &bo->dma_handle,
					 GFP_KERNEL, bo->dma_attrs);
	if (!bo->dma_cookie) {
		dev_err(dev, "Failed to allocate DMA buffer of size: %zu\n",
			bo->size);
		err = -ENOMEM;
		goto free_bo;
	}

	if (want_vaddr)
		bo->vaddr = bo->dma_cookie;

	err = dma_get_sgtable_attrs(dev, &bo->sgt, bo->dma_cookie,
				    bo->dma_handle, bo->size, bo->dma_attrs);
	if (err) {
		dev_err(dev, "Failed to get DMA buffer SG table: %d\n", err);
		goto free_attrs;
	}

	err = dma_map_sgtable(dev, &bo->sgt, bo->dma_dir, bo->dma_attrs);
	if (err) {
		dev_err(dev, "Failed to map DMA buffer SG table: %d\n", err);
		goto free_table;
	}

	if (vde->domain) {
		err = tegra_vde_iommu_map(vde, &bo->sgt, &bo->iova, bo->size);
		if (err) {
			dev_err(dev, "Failed to map DMA buffer IOVA: %d\n", err);
			goto unmap_sgtable;
		}

		bo->dma_addr = iova_dma_addr(&vde->iova, bo->iova);
	} else {
		bo->dma_addr = sg_dma_address(bo->sgt.sgl);
	}

	*ret_bo = bo;

	return 0;

unmap_sgtable:
	dma_unmap_sgtable(dev, &bo->sgt, bo->dma_dir, bo->dma_attrs);
free_table:
	sg_free_table(&bo->sgt);
free_attrs:
	dma_free_attrs(dev, bo->size, bo->dma_cookie, bo->dma_handle,
		       bo->dma_attrs);
	free_bo:
	kfree(bo);

	return err;
}

int tegra_vde_alloc_bo(struct tegra_vde *vde, struct tegra_vde_bo **ret_bo,
		       enum dma_data_direction dma_dir, size_t size)
{
	return __tegra_vde_alloc_bo(vde, ret_bo, dma_dir, size, false);
}

int tegra_vde_alloc_bo_kmap(struct tegra_vde *vde, struct tegra_vde_bo **ret_bo,
			    enum dma_data_direction dma_dir, size_t size)
{
	return __tegra_vde_alloc_bo(vde, ret_bo, dma_dir, size, true);
}

int tegra_vde_alloc_bo_cached(struct tegra_vde *vde,
			      struct tegra_vde_bo **ret_bo, size_t size)
{
	struct device *dev = vde->dev;
	struct tegra_vde_bo *bo;
	unsigned int i;
	int err = -ENOMEM;

	if (!vde->domain)
		return -EOPNOTSUPP;

	bo = kzalloc_obj(*bo);
	if (!bo)
		return -ENOMEM;

	bo->vde = vde;
	bo->size = PAGE_ALIGN(size);
	bo->dma_dir = DMA_BIDIRECTIONAL;
	bo->npages = bo->size >> PAGE_SHIFT;
	bo->pages = kvcalloc(bo->npages, sizeof(*bo->pages), GFP_KERNEL);
	if (!bo->pages)
		goto free_bo;

	for (i = 0; i < bo->npages; i++) {
		bo->pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!bo->pages[i])
			goto free_pages;
	}

	bo->vaddr = vmap(bo->pages, bo->npages, VM_MAP, PAGE_KERNEL);
	if (!bo->vaddr)
		goto free_pages;

	err = sg_alloc_table_from_pages(&bo->sgt, bo->pages, bo->npages, 0,
					bo->size, GFP_KERNEL);
	if (err)
		goto unmap_vaddr;

	/* only for cache maintenance; the VDE uses its own IOMMU domain */
	err = dma_map_sgtable(dev, &bo->sgt, bo->dma_dir, 0);
	if (err)
		goto free_table;

	err = tegra_vde_iommu_map(vde, &bo->sgt, &bo->iova, bo->size);
	if (err)
		goto unmap_sgtable;

	bo->dma_addr = iova_dma_addr(&vde->iova, bo->iova);
	*ret_bo = bo;

	return 0;

unmap_sgtable:
	dma_unmap_sgtable(dev, &bo->sgt, bo->dma_dir, 0);
free_table:
	sg_free_table(&bo->sgt);
unmap_vaddr:
	vunmap(bo->vaddr);
free_pages:
	for (i = 0; i < bo->npages && bo->pages[i]; i++)
		__free_page(bo->pages[i]);
	kvfree(bo->pages);
free_bo:
	kfree(bo);

	return err;
}

void tegra_vde_free_bo(struct tegra_vde_bo *bo)
{
	struct tegra_vde *vde = bo->vde;
	struct device *dev = vde->dev;

	if (bo->pages) {
		unsigned int i;

		tegra_vde_iommu_unmap(vde, bo->iova);
		dma_unmap_sgtable(dev, &bo->sgt, bo->dma_dir, 0);
		sg_free_table(&bo->sgt);
		vunmap(bo->vaddr);
		for (i = 0; i < bo->npages; i++)
			__free_page(bo->pages[i]);
		kvfree(bo->pages);
		kfree(bo);
		return;
	}

	if (vde->domain)
		tegra_vde_iommu_unmap(vde, bo->iova);

	dma_unmap_sgtable(dev, &bo->sgt, bo->dma_dir, bo->dma_attrs);

	sg_free_table(&bo->sgt);

	dma_free_attrs(dev, bo->size, bo->dma_cookie, bo->dma_handle,
		       bo->dma_attrs);
	kfree(bo);
}

void tegra_vde_zero_bo(struct tegra_vde_bo *bo, size_t len)
{
	struct sg_page_iter iter;
	size_t done = 0;

	if (WARN_ON_ONCE(len > bo->size))
		return;

	if (bo->vaddr) {
		memset(bo->vaddr, 0, len);
		return;
	}

	for_each_sg_page(bo->sgt.sgl, &iter, bo->sgt.nents, 0) {
		size_t n = min_t(size_t, PAGE_SIZE, len - done);
		void *p = kmap_local_page(sg_page_iter_page(&iter));

		memset(p, 0, n);
		kunmap_local(p);

		done += n;
		if (done >= len)
			break;
	}
}

static irqreturn_t tegra_vde_isr(int irq, void *data)
{
	struct tegra_vde *vde = data;

	if (completion_done(&vde->decode_completion))
		return IRQ_NONE;

	tegra_vde_set_bits(vde, 0, vde->frameid, 0x208);
	complete(&vde->decode_completion);

	return IRQ_HANDLED;
}

static __maybe_unused int tegra_vde_runtime_suspend(struct device *dev)
{
	struct tegra_vde *vde = dev_get_drvdata(dev);
	int err;

	if (!dev->pm_domain) {
		err = tegra_pmc_powergate_power_off(vde->pmc,
						    TEGRA_POWERGATE_VDEC);
		if (err) {
			dev_err(dev, "Failed to power down HW: %d\n", err);
			return err;
		}
	}

	clk_disable_unprepare(vde->clk);
	clk_disable_unprepare(vde->clk_bsev);
	reset_control_release(vde->rst_bsev);
	reset_control_release(vde->rst);
	reset_control_release(vde->rst_mc);

	return 0;
}

static __maybe_unused int tegra_vde_runtime_resume(struct device *dev)
{
	struct tegra_vde *vde = dev_get_drvdata(dev);
	int err;

	err = reset_control_acquire(vde->rst_mc);
	if (err) {
		dev_err(dev, "Failed to acquire mc reset: %d\n", err);
		return err;
	}

	err = reset_control_acquire(vde->rst);
	if (err) {
		dev_err(dev, "Failed to acquire reset: %d\n", err);
		goto release_mc_reset;
	}

	err = reset_control_acquire(vde->rst_bsev);
	if (err) {
		dev_err(dev, "Failed to acquire BSEV reset: %d\n", err);
		goto release_reset;
	}

	/* BSEV has its own gate and reset on T124 (vendor nvavp_reset_vde) */
	err = clk_prepare_enable(vde->clk_bsev);
	if (err) {
		dev_err(dev, "Failed to enable BSEV clock: %d\n", err);
		goto release_bsev_reset;
	}

	err = reset_control_reset(vde->rst_bsev);
	if (err) {
		dev_err(dev, "Failed to reset BSEV: %d\n", err);
		goto disable_bsev_clk;
	}

	if (!dev->pm_domain) {
		err = tegra_pmc_powergate_sequence_power_up(vde->pmc,
							    TEGRA_POWERGATE_VDEC,
							    vde->clk, vde->rst);
		if (err) {
			dev_err(dev, "Failed to power up HW : %d\n", err);
			goto disable_bsev_clk;
		}
	} else {
		/*
		 * tegra_pmc_powergate_sequence_power_up() leaves clocks enabled,
		 * while GENPD not.
		 */
		err = clk_prepare_enable(vde->clk);
		if (err) {
			dev_err(dev, "Failed to enable clock: %d\n", err);
			goto disable_bsev_clk;
		}
	}

	return 0;

disable_bsev_clk:
	clk_disable_unprepare(vde->clk_bsev);
release_bsev_reset:
	reset_control_release(vde->rst_bsev);
release_reset:
	reset_control_release(vde->rst);
release_mc_reset:
	reset_control_release(vde->rst_mc);

	return err;
}

static int tegra_vde_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct tegra_vde *vde;
	int irq, err;

	vde = devm_kzalloc(dev, sizeof(*vde), GFP_KERNEL);
	if (!vde)
		return -ENOMEM;

	platform_set_drvdata(pdev, vde);

	vde->soc = of_device_get_match_data(&pdev->dev);
	vde->dev = dev;

	vde->sxe = devm_platform_ioremap_resource_byname(pdev, "sxe");
	if (IS_ERR(vde->sxe))
		return PTR_ERR(vde->sxe);

	vde->bsev = devm_platform_ioremap_resource_byname(pdev, "bsev");
	if (IS_ERR(vde->bsev))
		return PTR_ERR(vde->bsev);

	vde->mbe = devm_platform_ioremap_resource_byname(pdev, "mbe");
	if (IS_ERR(vde->mbe))
		return PTR_ERR(vde->mbe);

	vde->ppe = devm_platform_ioremap_resource_byname(pdev, "ppe");
	if (IS_ERR(vde->ppe))
		return PTR_ERR(vde->ppe);

	vde->mce = devm_platform_ioremap_resource_byname(pdev, "mce");
	if (IS_ERR(vde->mce))
		return PTR_ERR(vde->mce);

	vde->tfe = devm_platform_ioremap_resource_byname(pdev, "tfe");
	if (IS_ERR(vde->tfe))
		return PTR_ERR(vde->tfe);

	vde->ppb = devm_platform_ioremap_resource_byname(pdev, "ppb");
	if (IS_ERR(vde->ppb))
		return PTR_ERR(vde->ppb);

	vde->vdma = devm_platform_ioremap_resource_byname(pdev, "vdma");
	if (IS_ERR(vde->vdma))
		return PTR_ERR(vde->vdma);

	vde->frameid = devm_platform_ioremap_resource_byname(pdev, "frameid");
	if (IS_ERR(vde->frameid))
		return PTR_ERR(vde->frameid);

	/* Research: the vendor H.264 ucode programs CBC_VRAM_ADDR every
	 * picture; the window is optional for older device trees.
	 */
	vde->cbc = devm_platform_ioremap_resource_byname(pdev, "cbc");
	if (IS_ERR(vde->cbc))
		vde->cbc = NULL;

	vde->clk = devm_clk_get(dev, "vde");
	if (PTR_ERR_OR_ZERO(vde->clk) == -ENOENT)
		vde->clk = devm_clk_get(dev, NULL);
	if (IS_ERR(vde->clk)) {
		err = PTR_ERR(vde->clk);
		dev_err(dev, "Could not get VDE clk %d\n", err);
		return err;
	}

	vde->rst = devm_reset_control_get_exclusive_released(dev, NULL);
	if (IS_ERR(vde->rst)) {
		err = PTR_ERR(vde->rst);
		dev_err(dev, "Could not get VDE reset %d\n", err);
		return err;
	}

	vde->clk_bsev = devm_clk_get_optional(dev, "bsev");
	if (IS_ERR(vde->clk_bsev))
		return dev_err_probe(dev, PTR_ERR(vde->clk_bsev),
				     "Could not get BSEV clk\n");

	vde->rst_bsev = devm_reset_control_get_optional_exclusive_released(dev, "bsev");
	if (IS_ERR(vde->rst_bsev))
		return dev_err_probe(dev, PTR_ERR(vde->rst_bsev),
				     "Could not get BSEV reset\n");

	if (vde->soc->has_bsev_clock && (!vde->clk_bsev || !vde->rst_bsev))
		return dev_err_probe(dev, -EINVAL,
				     "BSEV clock and reset are required\n");

	vde->rst_mc = devm_reset_control_get_optional_exclusive_released(dev, "mc");
	if (IS_ERR(vde->rst_mc)) {
		err = PTR_ERR(vde->rst_mc);
		dev_err(dev, "Could not get MC reset %d\n", err);
		return err;
	}

	vde->pmc = devm_tegra_pmc_get(dev);
	if (IS_ERR(vde->pmc))
		return dev_err_probe(dev, PTR_ERR(vde->pmc),
				     "failed to get PMC\n");

	irq = platform_get_irq_byname(pdev, "sync-token");
	if (irq < 0)
		return irq;

	err = devm_request_irq(dev, irq, tegra_vde_isr, 0,
			       dev_name(dev), vde);
	if (err) {
		dev_err(dev, "Could not request IRQ %d\n", err);
		return err;
	}

	err = devm_tegra_core_dev_init_opp_table_common(dev);
	if (err) {
		dev_err(dev, "Could initialize OPP table %d\n", err);
		return err;
	}

	vde->iram_pool = of_gen_pool_get(dev->of_node, "iram", 0);
	if (!vde->iram_pool) {
		dev_err(dev, "Could not get IRAM pool\n");
		return -EPROBE_DEFER;
	}

	vde->iram = gen_pool_dma_alloc(vde->iram_pool,
				       gen_pool_size(vde->iram_pool),
				       &vde->iram_lists_addr);
	if (!vde->iram) {
		dev_err(dev, "Could not reserve IRAM\n");
		return -ENOMEM;
	}

	vde->iram_sram = vde->iram;

	if (READ_ONCE(vde_iramzero)) {
		memset(vde->iram, 0, gen_pool_size(vde->iram_pool));
		wmb();
		dev_info(dev, "research iramzero %zu bytes\n",
			 gen_pool_size(vde->iram_pool));
	}

	if (READ_ONCE(vde_avphalt)) {
		/*
		 * Vendor nvavp_halt_avp/nvavp_reset_avp (nvavp_dev.c:687-740):
		 * FLOW_CTRL COP stop (0x60007004 = FLOW_MODE_STOP), clear the
		 * AVP OS inbox/outbox (RES_SEMA +0x10/+0x20) and the AVP reset
		 * vector (exception vectors +0x200).  The mainline kernel never
		 * touches the AVP; the vendor firmware from Android may still be
		 * resident.  Research-only.
		 */
		void __iomem *flow = devm_ioremap(dev, 0x60007000, 0x1000);
		void __iomem *sema = devm_ioremap(dev, 0x6000a000, 0x1000);
		void __iomem *vec = devm_ioremap(dev, 0x6000f000, 0x1000);
		void __iomem *car = devm_ioremap(dev, 0x60006000, 0x1000);

		if (flow)
			writel(0x40000000, flow + 0x04);
		if (sema) {
			writel(0, sema + 0x10);
			writel(0, sema + 0x20);
		}
		if (vec)
			writel(0, vec + 0x200);
		if (car) {
			/*
			 * Vendor tegra12_cop_clk_reset (tegra12_clocks.c:1670)
			 * asserts the COP/AVP reset with bit 1 of
			 * RST_DEVICES_SET_L (CAR + 0x300).  Keep it asserted to
			 * halt the resident AVP firmware (vendor
			 * nvavp_halt_avp does the same).
			 */
			writel(BIT(1), car + 0x300);
			udelay(2);
		}
		dev_info(dev,
			 "research avphalt flow=%px sema=%px vec=%px car=%px (COP stop+reset, mailboxes/vector cleared)\n",
			 flow, sema, vec, car);
	}

	INIT_LIST_HEAD(&vde->map_list);
	mutex_init(&vde->map_lock);
	init_completion(&vde->decode_completion);

	err = tegra_vde_iommu_init(vde);
	if (err) {
		dev_err(dev, "Failed to initialize IOMMU: %d\n", err);
		goto err_gen_free;
	}

	pm_runtime_enable(dev);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_set_autosuspend_delay(dev, 300);

	/*
	 * VDE partition may be left ON after bootloader, hence let's
	 * power-cycle it in order to put hardware into a predictable lower
	 * power state.
	 */
	err = pm_runtime_resume_and_get(dev);
	if (err)
		goto err_pm_runtime;

	/*
	 * RESEARCH-ONLY diagnostic (not for upstream): confirm that the DT
	 * windows decode to the VDE and capture reset-state register values.
	 */
	dev_info(dev, "VDE regs: SXE[00]=%08x SXE[08]=%08x SXE[10]=%08x "
		 "BSEV[18]=%08x BSEV[40]=%08x MBE[8c]=%08x "
		 "VDMA[00]=%08x FRAMEID[200]=%08x\n",
		 tegra_vde_readl(vde, vde->sxe, 0x00),
		 tegra_vde_readl(vde, vde->sxe, 0x08),
		 tegra_vde_readl(vde, vde->sxe, 0x10),
		 tegra_vde_readl(vde, vde->bsev, INTR_STATUS),
		 tegra_vde_readl(vde, vde->bsev, BSE_INT_ENB),
		 tegra_vde_readl(vde, vde->mbe, 0x8c),
		 tegra_vde_readl(vde, vde->vdma, 0x00),
		 tegra_vde_readl(vde, vde->frameid, 0x200));

	if (READ_ONCE(vde_ppeprobe)) {
		u32 ppe_st = 0, ppe_vdma;
		unsigned int ppe_wait;

		/*
		 * Vendor T124 PPE/deblocking init, from the AVP ucode
		 * FUN_00005c3c preamble: VDMA[0] RMW, PPE+0x08=0x20,
		 * PPE+0x00=3, poll PPE+0x00 bit4, PPE+0x0c =
		 * (reg | 1) & 0xffeffffd, PPE+0x40=3.  One-time at probe,
		 * with no decode in flight, so the deblocking state is
		 * deterministic instead of depending on the boot state.
		 */
		ppe_vdma = tegra_vde_readl(vde, vde->vdma, 0x00);
		tegra_vde_writel(vde, ppe_vdma | 0x10, vde->vdma, 0x00);
		tegra_vde_writel(vde, 0x00000020, vde->ppe, 0x08);
		tegra_vde_writel(vde, 0x00000003, vde->ppe, 0x00);
		for (ppe_wait = 0; ppe_wait < 0x400; ppe_wait++) {
			ppe_st = tegra_vde_readl(vde, vde->ppe, 0x00);
			if (!(ppe_st & 0x10))
				break;
			udelay(1);
		}
		ppe_vdma = tegra_vde_readl(vde, vde->ppe, 0x0c);
		tegra_vde_writel(vde, (ppe_vdma | 0x1) & 0xffeffffd,
				 vde->ppe, 0x0c);
		tegra_vde_writel(vde, 0x00000003, vde->ppe, 0x40);
		dev_info(dev,
			 "research ppeprobe st=%08x wait=%u cfg=%08x pp40=%08x\n",
			 ppe_st, ppe_wait,
			 tegra_vde_readl(vde, vde->ppe, 0x0c),
			 tegra_vde_readl(vde, vde->ppe, 0x40));
	}

	pm_runtime_put(dev);

	err = tegra_vde_alloc_bo(vde, &vde->secure_bo, DMA_FROM_DEVICE, 4096);
	if (err) {
		dev_err(dev, "Failed to allocate secure BO: %d\n", err);
		goto err_pm_runtime;
	}

	vde->a2_list_size = 0x4000;
	vde->a2_list = dma_alloc_coherent(dev, vde->a2_list_size,
					  &vde->a2_list_addr, GFP_KERNEL);
	if (!vde->a2_list) {
		dev_err(dev, "Failed to allocate A2 research list\n");
		err = -ENOMEM;
		goto err_free_secure_bo;
	}

	/*
	 * Research: backing store for the vendor c4 scratch region used by the
	 * A4/A5 and A6/A7 MBE registers when the final-control bits 0/4 enable
	 * those paths.  Two MBcount*0x60 halves; the vendor zeroes the first
	 * one each picture and addresses the second at +MBcount*0x60.
	 *
	 * Must go through tegra_vde_alloc_bo(): dma_alloc_coherent() IOVAs
	 * are readable by MBE but fault on the vdembew write path.
	 */
	err = tegra_vde_alloc_bo_kmap(vde, &vde->c4_bo, DMA_BIDIRECTIONAL,
				      SZ_1M);
	if (err)
		dev_warn(dev, "research: no c4 BO, A4/A6 paths stay disabled\n");
	else
		dev_info(dev, "research: c4 BO iova=%pad size=%#zx a2_list=%pad\n",
			 &vde->c4_bo->dma_addr, vde->c4_bo->size,
			 &vde->a2_list_addr);

	if (vde->soc->has_bsev_clock) {
		tegra_vde_h264_t124_defaults();
		tegra_vde_v4l2_t124_defaults();
	}

	err = tegra_vde_v4l2_init(vde);
	if (err) {
		dev_err(dev, "Failed to initialize V4L2: %d\n", err);
		goto err_free_secure_bo;
	}

	return 0;

err_free_secure_bo:
	if (vde->c4_bo) {
		tegra_vde_free_bo(vde->c4_bo);
		vde->c4_bo = NULL;
	}
	tegra_vde_free_bo(vde->secure_bo);
err_pm_runtime:
	pm_runtime_dont_use_autosuspend(dev);
	pm_runtime_disable(dev);

	tegra_vde_iommu_deinit(vde);

err_gen_free:
	gen_pool_free(vde->iram_pool, (unsigned long)vde->iram_sram,
		      gen_pool_size(vde->iram_pool));

	return err;
}

static void tegra_vde_remove(struct platform_device *pdev)
{
	struct tegra_vde *vde = platform_get_drvdata(pdev);
	struct device *dev = &pdev->dev;

	tegra_vde_v4l2_deinit(vde);
	tegra_vde_free_bo(vde->secure_bo);

	/*
	 * As it increments RPM usage_count even on errors, we don't need to
	 * check the returned code here.
	 */
	pm_runtime_get_sync(dev);

	pm_runtime_dont_use_autosuspend(dev);
	pm_runtime_disable(dev);

	/*
	 * Balance RPM state, the VDE power domain is left ON and hardware
	 * is clock-gated. It's safe to reboot machine now.
	 */
	pm_runtime_put_noidle(dev);
	clk_disable_unprepare(vde->clk);

	tegra_vde_dmabuf_cache_unmap_all(vde);
	if (vde->c4_bo) {
		tegra_vde_free_bo(vde->c4_bo);
		vde->c4_bo = NULL;
	}
	tegra_vde_iommu_deinit(vde);

	gen_pool_free(vde->iram_pool, (unsigned long)vde->iram_sram,
		      gen_pool_size(vde->iram_pool));
}

static void tegra_vde_shutdown(struct platform_device *pdev)
{
	/*
	 * On some devices bootloader isn't ready to a power-gated VDE on
	 * a warm-reboot, machine will hang in that case.
	 */
	pm_runtime_get_sync(&pdev->dev);
}

static __maybe_unused int tegra_vde_pm_suspend(struct device *dev)
{
	struct tegra_vde *vde = dev_get_drvdata(dev);
	int err;

	/* stop scheduling m2m jobs and wait for the one in flight */
	v4l2_m2m_suspend(vde->m2m);

	err = pm_runtime_force_suspend(dev);
	if (err < 0) {
		v4l2_m2m_resume(vde->m2m);
		return err;
	}

	return 0;
}

static __maybe_unused int tegra_vde_pm_resume(struct device *dev)
{
	struct tegra_vde *vde = dev_get_drvdata(dev);
	int err;

	err = pm_runtime_force_resume(dev);
	if (err < 0)
		return err;

	v4l2_m2m_resume(vde->m2m);

	return 0;
}

static const struct dev_pm_ops tegra_vde_pm_ops = {
	SET_RUNTIME_PM_OPS(tegra_vde_runtime_suspend,
			   tegra_vde_runtime_resume,
			   NULL)
	SET_SYSTEM_SLEEP_PM_OPS(tegra_vde_pm_suspend,
				tegra_vde_pm_resume)
};

static const u32 tegra124_decoded_fmts[] = {
	/* Linear planar 4:2:0; T124 pitch rule is 0x40-byte alignment. */
	V4L2_PIX_FMT_YUV420M,
	/* semi-planar, produced by the CPU detile only */
	V4L2_PIX_FMT_NV12M,
};

static const struct tegra_coded_fmt_desc tegra124_coded_fmts[] = {
	{
		.fourcc = V4L2_PIX_FMT_H264_SLICE,
		.frmsize = {
			.min_width = 16,
			.max_width = 1920,
			.step_width = 16,
			.min_height = 16,
			.max_height = 2032,
			.step_height = 16,
		},
		.num_decoded_fmts = ARRAY_SIZE(tegra124_decoded_fmts),
		.decoded_fmts = tegra124_decoded_fmts,
		.decode_run = tegra_vde_h264_decode_run,
		.decode_wait = tegra_vde_h264_decode_wait,
	},
};

static const u32 tegra20_decoded_fmts[] = {
	V4L2_PIX_FMT_YUV420M,
	V4L2_PIX_FMT_YVU420M,
};

static const struct tegra_coded_fmt_desc tegra20_coded_fmts[] = {
	{
		.fourcc = V4L2_PIX_FMT_H264_SLICE,
		.frmsize = {
			.min_width = 16,
			.max_width = 1920,
			.step_width = 16,
			.min_height = 16,
			.max_height = 2032,
			.step_height = 16,
		},
		.num_decoded_fmts = ARRAY_SIZE(tegra20_decoded_fmts),
		.decoded_fmts = tegra20_decoded_fmts,
		.decode_run = tegra_vde_h264_decode_run,
		.decode_wait = tegra_vde_h264_decode_wait,
	},
};

static const struct tegra_vde_soc tegra124_vde_soc = {
	.supports_ref_pic_marking = true,
	.has_bsev_clock = true,
	.has_second_frame_ptrs = true,
	.coded_fmts = tegra124_coded_fmts,
	.num_coded_fmts = ARRAY_SIZE(tegra124_coded_fmts),
};

static const struct tegra_vde_soc tegra114_vde_soc = {
	.supports_ref_pic_marking = true,
	.coded_fmts = tegra20_coded_fmts,
	.num_coded_fmts = ARRAY_SIZE(tegra20_coded_fmts),
};

static const struct tegra_vde_soc tegra30_vde_soc = {
	.supports_ref_pic_marking = false,
	.coded_fmts = tegra20_coded_fmts,
	.num_coded_fmts = ARRAY_SIZE(tegra20_coded_fmts),
};

static const struct tegra_vde_soc tegra20_vde_soc = {
	.supports_ref_pic_marking = false,
	.coded_fmts = tegra20_coded_fmts,
	.num_coded_fmts = ARRAY_SIZE(tegra20_coded_fmts),
};

static const struct of_device_id tegra_vde_of_match[] = {
	{ .compatible = "nvidia,tegra124-vde", .data = &tegra124_vde_soc },
	{ .compatible = "nvidia,tegra114-vde", .data = &tegra114_vde_soc },
	{ .compatible = "nvidia,tegra30-vde", .data = &tegra30_vde_soc },
	{ .compatible = "nvidia,tegra20-vde", .data = &tegra20_vde_soc },
	{ },
};
MODULE_DEVICE_TABLE(of, tegra_vde_of_match);

static struct platform_driver tegra_vde_driver = {
	.probe		= tegra_vde_probe,
	.remove		= tegra_vde_remove,
	.shutdown	= tegra_vde_shutdown,
	.driver		= {
		.name		= "tegra-vde",
		.of_match_table = tegra_vde_of_match,
		.pm		= &tegra_vde_pm_ops,
	},
};
module_platform_driver(tegra_vde_driver);

MODULE_DESCRIPTION("NVIDIA Tegra Video Decoder driver");
MODULE_AUTHOR("Dmitry Osipenko <digetx@gmail.com>");
MODULE_LICENSE("GPL");
