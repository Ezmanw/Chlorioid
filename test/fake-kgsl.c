// SPDX-License-Identifier: GPL-2.0
/*
 * An Adreno GPU that is none, for the test machine's kernel: what the driver of
 * a real one does with memory, commands (only CP_MEM_WRITE), fences and files,
 * and as strict about it. Work takes 200 us.
 */
#include <linux/anon_inodes.h>
#include <linux/delay.h>
#include <linux/dma-buf.h>
#include <linux/dma-fence.h>
#include <linux/file.h>
#include <linux/iosys-map.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>
#include "msm_kgsl.h"

#define VA 0x500000000ull

struct obj { struct kref ref; void *mem; size_t size; struct dma_buf *buf; struct iosys_map map; };
struct ctx { spinlock_t lock; u64 fence_ctx; atomic_t queued; unsigned int retired; struct list_head waits; struct file *owner; };
struct ts_fence { struct dma_fence f; struct list_head l; unsigned int ts; };
struct job { struct work_struct w; struct ctx *c; u64 to[16]; u32 v[16]; int n; unsigned int ts; struct dma_fence *wait[8]; int nwait; };

static DEFINE_XARRAY_ALLOC1(objs);	/* one process: shared by all files, as there */
static DEFINE_XARRAY_ALLOC1(ctxs);
static struct workqueue_struct *wq;
static atomic_t nobjs, nctxs, nfiles;

static void obj_free(struct kref *r)
{
	struct obj *o = container_of(r, struct obj, ref);

	if (o->buf) {
		dma_buf_vunmap_unlocked(o->buf, &o->map);
		dma_buf_put(o->buf);
	} else {
		vfree(o->mem);
	}
	kfree(o);
	atomic_dec(&nobjs);
}

static void vm_open(struct vm_area_struct *v) { kref_get(&((struct obj *)v->vm_private_data)->ref); }
static void vm_close(struct vm_area_struct *v) { kref_put(&((struct obj *)v->vm_private_data)->ref, obj_free); }
static const struct vm_operations_struct vm_ops = { .open = vm_open, .close = vm_close };

static int fk_mmap(struct file *f, struct vm_area_struct *v)
{
	struct obj *o = xa_load(&objs, v->vm_pgoff);
	int r;

	if (!o || o->buf)
		return -EINVAL;
	if (v->vm_end - v->vm_start != o->size)	/* as the real one: all of it */
		return -ERANGE;
	v->vm_pgoff = 0;
	r = remap_vmalloc_range(v, o->mem, 0);
	if (r)
		return r;
	kref_get(&o->ref);
	v->vm_private_data = o;
	v->vm_ops = &vm_ops;
	return 0;
}

static u32 *at(u64 va)
{
	unsigned long id;
	struct obj *o;

	/* 256 MB of addresses each */
	id = (va - VA) >> 28;
	o = xa_load(&objs, id);
	if (!o || ((va - VA) & 0xfffffff) + 4 > o->size)
		return NULL;
	return o->mem + ((va - VA) & 0xfffffff);
}

static const char *name(struct dma_fence *f) { return "fake"; }
static const struct dma_fence_ops fops_f = { .get_driver_name = name, .get_timeline_name = name };

static void work(struct work_struct *w)
{
	struct job *j = container_of(w, struct job, w);
	struct ts_fence *t, *n;
	unsigned long fl;

	for (int i = 0; i < j->nwait; i++) {
		dma_fence_wait(j->wait[i], false);
		dma_fence_put(j->wait[i]);
	}
	usleep_range(200, 250);
	for (int i = 0; i < j->n; i++) {
		u32 *p = at(j->to[i]);

		if (p)
			WRITE_ONCE(*p, j->v[i]);
		else
			pr_err("fake-kgsl: GPU fault at %llx\n", j->to[i]);
	}
	smp_wmb();
	spin_lock_irqsave(&j->c->lock, fl);
	j->c->retired = j->ts;
	list_for_each_entry_safe(t, n, &j->c->waits, l)
		if ((int)(j->c->retired - t->ts) >= 0) {
			list_del(&t->l);
			dma_fence_signal_locked(&t->f);
			dma_fence_put(&t->f);
		}
	spin_unlock_irqrestore(&j->c->lock, fl);
	kfree(j);
}

static struct obj *obj_new(size_t size, u32 *id)
{
	struct obj *o = kzalloc(sizeof(*o), GFP_KERNEL);

	kref_init(&o->ref);
	o->size = PAGE_ALIGN(size);
	if (size) {
		o->mem = vmalloc_user(o->size);
		if (!o->mem) { kfree(o); return NULL; }
	}
	atomic_inc(&nobjs);
	return xa_alloc(&objs, id, o, xa_limit_31b, GFP_KERNEL) ? NULL : o;
}

static int command(struct kgsl_gpu_command *c)
{
	struct ctx *x = xa_load(&ctxs, c->context_id);
	struct kgsl_command_object o;
	struct job *j;

	if (!x || !c->numcmds || c->cmdsize != sizeof(o))
		return -EINVAL;
	j = kzalloc(sizeof(*j), GFP_KERNEL);
	for (int i = 0; i < c->numcmds; i++) {
		if (copy_from_user(&o, (void __user *)(uintptr_t)(c->cmdlist + i * sizeof(o)), sizeof(o)))
			return -EFAULT;
		for (u64 a = o.gpuaddr, e = a + o.size; a < e;) {
			u32 *p = at(a);

			if (!p)
				return -EINVAL;
			if ((p[0] >> 28) == 4) {	/* registers: there are none */
				a += 4 + (p[0] & 0x7f) * 4;
				continue;
			}
			if ((p[0] >> 28) != 7)
				return -EPROTO;
			if (((p[0] >> 16) & 0x7f) == 0x3d && j->n < 16) {
				j->to[j->n] = p[1] | (u64)p[2] << 32;
				j->v[j->n++] = p[3];
			}
			a += 4 + (p[0] & 0x3fff) * 4;
		}
	}
	for (int i = 0; i < c->numsyncs && i < 8; i++) {
		struct kgsl_command_syncpoint s;
		int fd;

		if (c->syncsize != sizeof(s) || copy_from_user(&s, (void __user *)(uintptr_t)(c->synclist + i * sizeof(s)), sizeof(s)))
			return -EFAULT;
		if (s.type != KGSL_CMD_SYNCPOINT_TYPE_FENCE)
			continue;
		if (s.size != 4 || copy_from_user(&fd, (void __user *)(uintptr_t)s.priv, 4))
			return -EFAULT;
		j->wait[j->nwait] = sync_file_get_fence(fd);
		if (!j->wait[j->nwait++])
			return -EINVAL;
	}
	j->c = x;
	j->ts = c->timestamp = atomic_inc_return(&x->queued);
	INIT_WORK(&j->w, work);
	queue_work(wq, &j->w);
	return 0;
}

static int event(struct kgsl_timestamp_event *e)
{
	struct ctx *x = xa_load(&ctxs, e->context_id);
	struct ts_fence *t;
	struct sync_file *s;
	int fd;

	if (!x || e->type != KGSL_TIMESTAMP_EVENT_FENCE || e->len != 4)
		return -EINVAL;
	t = kzalloc(sizeof(*t), GFP_KERNEL);
	t->ts = e->timestamp;
	dma_fence_init(&t->f, &fops_f, &x->lock, x->fence_ctx, e->timestamp);
	s = sync_file_create(&t->f);
	spin_lock_irq(&x->lock);
	if ((int)(x->retired - t->ts) >= 0) {
		dma_fence_signal_locked(&t->f);
		spin_unlock_irq(&x->lock);
		dma_fence_put(&t->f);
	} else {
		list_add_tail(&t->l, &x->waits);
		spin_unlock_irq(&x->lock);
	}
	fd = get_unused_fd_flags(O_CLOEXEC);
	fd_install(fd, s->file);
	return copy_to_user(e->priv, &fd, 4) ? -EFAULT : 0;
}

static long fk_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	u8 b[256] __aligned(8);
	int r = 0;

	if (_IOC_SIZE(cmd) > sizeof(b) || copy_from_user(b, (void __user *)arg, _IOC_SIZE(cmd)))
		return -EFAULT;
	switch (cmd) {
	case IOCTL_KGSL_DEVICE_GETPROPERTY: {
		struct kgsl_device_getproperty *g = (void *)b;
		struct kgsl_devinfo i = { .chip_id = 0x44050001, .gmem_sizebytes = 12 << 20 };
		u64 v;

		if (g->type == KGSL_PROP_DEVICE_INFO && g->sizebytes == sizeof(i))
			return copy_to_user(g->value, &i, sizeof(i)) ? -EFAULT : 0;
		switch (g->type) {
		case KGSL_PROP_UCHE_GMEM_VADDR: v = 0; break;
		case KGSL_PROP_GPU_RESET_STAT: v = KGSL_CTX_STAT_NO_ERROR; break;
		case KGSL_PROP_HIGHEST_BANK_BIT: v = 16; break;
		case KGSL_PROP_UBWC_MODE: v = KGSL_UBWC_5_0; break;
		case KGSL_PROP_GPU_VA64_SIZE: v = 1ull << 40; break;
		default: return -EINVAL;
		}
		if (g->sizebytes > sizeof(v))
			return -EINVAL;
		return copy_to_user(g->value, &v, g->sizebytes) ? -EFAULT : 0;
	}
	case IOCTL_KGSL_DRAWCTXT_CREATE: {
		struct ctx *x = kzalloc(sizeof(*x), GFP_KERNEL);

		spin_lock_init(&x->lock);
		INIT_LIST_HEAD(&x->waits);
		x->fence_ctx = dma_fence_context_alloc(1);
		r = xa_alloc(&ctxs, &((struct kgsl_drawctxt_create *)b)->drawctxt_id, x, xa_limit_31b, GFP_KERNEL);
		atomic_inc(&nctxs);
		break;
	}
	case IOCTL_KGSL_DRAWCTXT_DESTROY:
		if (!xa_erase(&ctxs, *(u32 *)b))
			return -EINVAL;
		atomic_dec(&nctxs);
		break;
	case IOCTL_KGSL_GPUMEM_ALLOC_ID: {
		struct kgsl_gpumem_alloc_id *a = (void *)b;
		struct obj *o = a->size ? obj_new(a->size, &a->id) : NULL;

		if (!o)
			return -ENOMEM;
		a->mmapsize = o->size;
		a->gpuaddr = VA + ((u64)a->id << 28);
		break;
	}
	case IOCTL_KGSL_GPUMEM_FREE_ID: {
		struct obj *o = xa_erase(&objs, *(u32 *)b);

		if (!o)
			return -EINVAL;
		kref_put(&o->ref, obj_free);
		break;
	}
	case IOCTL_KGSL_GPUOBJ_IMPORT: {
		struct kgsl_gpuobj_import *i = (void *)b;
		struct obj *o;
		int fd;

		if (i->type != KGSL_USER_MEM_TYPE_DMABUF || copy_from_user(&fd, (void __user *)(uintptr_t)i->priv, 4))
			return -EINVAL;
		o = obj_new(0, &i->id);
		o->buf = dma_buf_get(fd);
		if (IS_ERR(o->buf) || dma_buf_vmap_unlocked(o->buf, &o->map))
			return -EBADF;
		o->mem = o->map.vaddr;
		o->size = o->buf->size;
		break;
	}
	case IOCTL_KGSL_GPUOBJ_INFO: {
		struct kgsl_gpuobj_info *i = (void *)b;
		struct obj *o = xa_load(&objs, i->id);

		if (!o)
			return -EINVAL;
		i->size = o->size;
		i->gpuaddr = VA + ((u64)i->id << 28);
		break;
	}
	case IOCTL_KGSL_CMDSTREAM_READTIMESTAMP_CTXTID: {
		struct kgsl_cmdstream_readtimestamp_ctxtid *t = (void *)b;
		struct ctx *x = xa_load(&ctxs, t->context_id);

		if (!x)
			return -EINVAL;
		t->timestamp = READ_ONCE(x->retired);
		break;
	}
	case IOCTL_KGSL_GPU_COMMAND: r = command((void *)b); break;
	case IOCTL_KGSL_TIMESTAMP_EVENT: return event((void *)b);
	default: return -ENOTTY;
	}
	if (!r && _IOC_DIR(cmd) & _IOC_READ && copy_to_user((void __user *)arg, b, _IOC_SIZE(cmd)))
		r = -EFAULT;
	return r;
}

/* What is left over: "objects contexts files" */
static ssize_t fk_read(struct file *f, char __user *to, size_t n, loff_t *pos)
{
	char b[64];

	return simple_read_from_buffer(to, n, pos, b, sprintf(b, "%d %d %d\n", atomic_read(&nobjs), atomic_read(&nctxs), atomic_read(&nfiles)));
}

static int fk_open(struct inode *i, struct file *f) { atomic_inc(&nfiles); return 0; }
static int fk_release(struct inode *i, struct file *f) { atomic_dec(&nfiles); return 0; }

static const struct file_operations fk_fops = {
	.owner = THIS_MODULE, .open = fk_open, .release = fk_release, .read = fk_read, .unlocked_ioctl = fk_ioctl, .mmap = fk_mmap,
};
static struct miscdevice dev = { .minor = MISC_DYNAMIC_MINOR, .name = "kgsl-3d0", .mode = 0666, .fops = &fk_fops };

static int __init fk_init(void)
{
	wq = alloc_ordered_workqueue("fake-kgsl", 0);
	return misc_register(&dev);
}
device_initcall(fk_init);
