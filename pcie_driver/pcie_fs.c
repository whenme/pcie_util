// SPDX-License-Identifier: GPL-2.0
/*
 * pciefs - simple pseudo-filesystem mounted at /dev/pcie
 *
 *   /dev/pcie/<bdf>/vendor|device|class|config
 *   /dev/pcie/<bdf>/barN_mem         memory BARs; read/write (no bind)
 *   /dev/pcie/<bdf>/barN_io          I/O BARs; read/write (no bind)
 *   /dev/pcie/<bdf>/ctl              ioctl (no bind; IRQ needs optional bind)
 *   /dev/pcie/<bdf>/resourceN[_wc]   mmap memory BARs (no bind)
 *
 * Copyright Advanced Micro Devices, Inc. All rights reserved.
 */

#include <linux/version.h>
#include <linux/fs.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 0, 0)
#include <linux/fs_context.h>
#endif
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kmod.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mount.h>
#include <linux/mutex.h>
#include <linux/namei.h>
#include <linux/pagemap.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "pcie_internal.h"

#define PCIEFS_MAGIC 0x50434945 /* 'PCIE' */

struct pciefs_entry;

struct pciefs_res_priv {
	struct pciefs_entry *entry;
	unsigned int bar;
	bool write_combine;
};

struct pciefs_entry {
	struct list_head list;
	struct pci_dev *pdev;
	struct pcie_dev *owned;
	char name[PCIE_NAME_LEN];
	u8 hdr_type;
	u32 cfg_size;
	bool allow_bar_write;

	u32 bar_flags[PCIE_BAR_COUNT];
	u64 bar_start[PCIE_BAR_COUNT];
	u64 bar_length[PCIE_BAR_COUNT];
	struct mutex bar_lock;

	struct dentry *dir;
	struct dentry *f_vendor;
	struct dentry *f_device;
	struct dentry *f_class;
	struct dentry *f_config;
	struct dentry *f_ctl;
	struct dentry *f_resource[PCIE_BAR_COUNT];
	struct dentry *f_resource_wc[PCIE_BAR_COUNT];
	struct dentry *f_bar_mem[PCIE_BAR_COUNT];
	struct dentry *f_bar_io[PCIE_BAR_COUNT];
	struct pciefs_res_priv res_priv[PCIE_BAR_COUNT];
	struct pciefs_res_priv res_priv_wc[PCIE_BAR_COUNT];
	struct pciefs_res_priv bar_priv[PCIE_BAR_COUNT];
};

static struct vfsmount *pciefs_mnt;
static struct dentry *pciefs_root;
static DEFINE_MUTEX(pciefs_lock);
static LIST_HEAD(pciefs_entries);
static bool pciefs_mounted_on_dev;

static struct dentry *pciefs_create_file(struct dentry *parent, const char *name,
					umode_t mode, const struct file_operations *fops,
					void *private);
static void pciefs_remove_dentry(struct dentry *dentry);

/* ---- attribute helpers (sysfs-compatible text) ---- */

static ssize_t pciefs_attr_read(struct file *file, char __user *buf, size_t count,
				loff_t *ppos, const char *text)
{
	size_t len = strlen(text);

	return simple_read_from_buffer(buf, count, ppos, text, len);
}

static ssize_t pciefs_vendor_read(struct file *file, char __user *buf, size_t count,
				  loff_t *ppos)
{
	struct pciefs_entry *entry = file->private_data;
	char text[16];

	snprintf(text, sizeof(text), "0x%04x\n", entry->pdev->vendor);
	return pciefs_attr_read(file, buf, count, ppos, text);
}

static ssize_t pciefs_device_read(struct file *file, char __user *buf, size_t count,
				  loff_t *ppos)
{
	struct pciefs_entry *entry = file->private_data;
	char text[16];

	snprintf(text, sizeof(text), "0x%04x\n", entry->pdev->device);
	return pciefs_attr_read(file, buf, count, ppos, text);
}

static ssize_t pciefs_class_read(struct file *file, char __user *buf, size_t count,
				 loff_t *ppos)
{
	struct pciefs_entry *entry = file->private_data;
	char text[16];

	snprintf(text, sizeof(text), "0x%06x\n", entry->pdev->class & 0xffffff);
	return pciefs_attr_read(file, buf, count, ppos, text);
}

static int pciefs_attr_open(struct inode *inode, struct file *file)
{
	file->private_data = inode->i_private;
	return 0;
}

static const struct file_operations pciefs_vendor_fops = {
	.owner = THIS_MODULE,
	.open = pciefs_attr_open,
	.read = pciefs_vendor_read,
	.llseek = default_llseek,
};

static const struct file_operations pciefs_device_fops = {
	.owner = THIS_MODULE,
	.open = pciefs_attr_open,
	.read = pciefs_device_read,
	.llseek = default_llseek,
};

static const struct file_operations pciefs_class_fops = {
	.owner = THIS_MODULE,
	.open = pciefs_attr_open,
	.read = pciefs_class_read,
	.llseek = default_llseek,
};

/* ---- config ---- */

static int pciefs_config_open(struct inode *inode, struct file *file)
{
	struct pciefs_entry *entry = inode->i_private;
	int ret;

	if (!pcie_allowed())
		return -EPERM;
	if (!entry || !entry->pdev)
		return -ENODEV;

	if (entry->owned) {
		ret = pcie_open_owned(entry->owned, file);
		if (ret)
			return ret;
	}

	file->private_data = entry;
	return 0;
}

static int pciefs_config_release(struct inode *inode, struct file *file)
{
	struct pciefs_entry *entry = file->private_data;

	(void)inode;
	if (entry && entry->owned)
		pcie_release_owned(entry->owned, file);
	return 0;
}

static ssize_t pciefs_config_read(struct file *file, char __user *buf, size_t count,
				  loff_t *ppos)
{
	struct pciefs_entry *entry = file->private_data;
	u8 *kbuf;
	u32 cfg_size;
	int ret;

	if (!entry || !entry->pdev)
		return -ENODEV;
	if (entry->owned && (entry->owned->removing || !entry->owned->ready))
		return -ENODEV;
	if (*ppos < 0)
		return -EINVAL;
	if (count == 0)
		return 0;

	cfg_size = entry->owned ? entry->owned->cfg_size : entry->cfg_size;
	if ((u64)*ppos > cfg_size || count > cfg_size - (u64)*ppos)
		return -EFAULT;

	kbuf = kmalloc(count, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	ret = pcie_cfg_read_bytes_pdev(entry->pdev, (u32)*ppos, kbuf, (u32)count);
	if (!ret && copy_to_user(buf, kbuf, count))
		ret = -EFAULT;
	kfree(kbuf);
	if (ret)
		return ret;
	*ppos += count;
	return count;
}

static ssize_t pciefs_config_write(struct file *file, const char __user *buf, size_t count,
				   loff_t *ppos)
{
	struct pciefs_entry *entry = file->private_data;
	u8 *kbuf;
	u32 cfg_size;
	bool allow_bar;
	u8 hdr_type;
	int ret;

	if (!entry || !entry->pdev)
		return -ENODEV;
	if (entry->owned && (entry->owned->removing || !entry->owned->ready))
		return -ENODEV;
	if (*ppos < 0)
		return -EINVAL;
	if (count == 0)
		return 0;

	if (entry->owned) {
		cfg_size = entry->owned->cfg_size;
		hdr_type = entry->owned->hdr_type;
		allow_bar = entry->owned->allow_bar_write;
	} else {
		cfg_size = entry->cfg_size;
		hdr_type = entry->hdr_type;
		allow_bar = entry->allow_bar_write;
	}

	if ((u64)*ppos > cfg_size || count > cfg_size - (u64)*ppos)
		return -EFAULT;
	if (pcie_cfg_write_denied_pdev(entry->pdev, hdr_type, allow_bar, (u64)*ppos, count))
		return -EPERM;

	kbuf = kmalloc(count, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;
	if (copy_from_user(kbuf, buf, count)) {
		kfree(kbuf);
		return -EFAULT;
	}

	ret = pcie_cfg_write_bytes_pdev(entry->pdev, (u32)*ppos, kbuf, (u32)count, hdr_type,
				       allow_bar);
	kfree(kbuf);
	if (ret)
		return ret;
	*ppos += count;
	return count;
}

static const struct file_operations pciefs_config_fops = {
	.owner = THIS_MODULE,
	.open = pciefs_config_open,
	.release = pciefs_config_release,
	.read = pciefs_config_read,
	.write = pciefs_config_write,
	.llseek = default_llseek,
};

/* ---- ctl (ioctl surface; available without bind) ---- */

static int pciefs_ctl_open(struct inode *inode, struct file *file)
{
	struct pciefs_entry *entry = inode->i_private;
	int ret;

	if (!pcie_allowed())
		return -EPERM;
	if (!entry || !entry->pdev)
		return -ENODEV;

	if (entry->owned) {
		ret = pcie_open_owned(entry->owned, file);
		if (ret)
			return ret;
	}
	file->private_data = entry;
	return 0;
}

static int pciefs_ctl_release(struct inode *inode, struct file *file)
{
	struct pciefs_entry *entry = file->private_data;

	(void)inode;
	if (entry && entry->owned)
		pcie_release_owned(entry->owned, file);
	return 0;
}

static long pciefs_ctl_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct pciefs_entry *entry = file->private_data;

	if (!entry || !entry->pdev)
		return -ENODEV;
	if (entry->owned)
		return pcie_owned_ioctl(entry->owned, cmd, arg);
	return pcie_pdev_ioctl(entry->pdev, entry->hdr_type, entry->cfg_size,
			       entry->allow_bar_write, entry->bar_flags, entry->bar_start,
			       entry->bar_length, cmd, arg);
}

static const struct file_operations pciefs_ctl_fops = {
	.owner = THIS_MODULE,
	.open = pciefs_ctl_open,
	.release = pciefs_ctl_release,
	.unlocked_ioctl = pciefs_ctl_ioctl,
	.llseek = noop_llseek,
};

/* ---- resourceN / resourceN_wc (mmap; available without bind) ---- */

static int pciefs_resource_open(struct inode *inode, struct file *file)
{
	struct pciefs_res_priv *res = inode->i_private;
	struct pciefs_entry *entry;
	int ret;

	if (!pcie_allowed())
		return -EPERM;
	if (!res || !res->entry || !res->entry->pdev)
		return -ENODEV;

	entry = res->entry;
	if (entry->owned) {
		ret = pcie_open_owned(entry->owned, file);
		if (ret)
			return ret;
	}
	file->private_data = res;
	return 0;
}

static int pciefs_resource_release(struct inode *inode, struct file *file)
{
	struct pciefs_res_priv *res = file->private_data;

	(void)inode;
	if (res && res->entry && res->entry->owned)
		pcie_release_owned(res->entry->owned, file);
	return 0;
}

static int pciefs_resource_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct pciefs_res_priv *res = file->private_data;
	struct pciefs_entry *entry;

	if (!res || !res->entry)
		return -ENODEV;
	entry = res->entry;
	if (res->bar >= PCIE_BAR_COUNT)
		return -EINVAL;
	if (entry->owned)
		return pcie_owned_mmap_bar(entry->owned, vma, res->bar, res->write_combine);
	return pcie_mmap_bar_phys(entry->bar_start[res->bar], entry->bar_length[res->bar],
				  entry->bar_flags[res->bar], vma, res->write_combine);
}

static const struct file_operations pciefs_resource_fops = {
	.owner = THIS_MODULE,
	.open = pciefs_resource_open,
	.release = pciefs_resource_release,
	.mmap = pciefs_resource_mmap,
	.llseek = default_llseek,
};

/* ---- barN_mem / barN_io (read/write BAR space; no bind required) ---- */

static int pciefs_bar_open(struct inode *inode, struct file *file)
{
	struct pciefs_res_priv *res = inode->i_private;

	if (!pcie_allowed())
		return -EPERM;
	if (!res || !res->entry || !res->entry->pdev)
		return -ENODEV;
	file->private_data = res;
	return 0;
}

static int pciefs_bar_release(struct inode *inode, struct file *file)
{
	(void)inode;
	(void)file;
	return 0;
}

static ssize_t pciefs_bar_mem_read(struct file *file, char __user *buf, size_t count,
				   loff_t *ppos)
{
	struct pciefs_res_priv *res = file->private_data;
	struct pciefs_entry *entry;
	ssize_t ret;

	if (!res || !res->entry)
		return -ENODEV;
	entry = res->entry;
	if (res->bar >= PCIE_BAR_COUNT)
		return -EINVAL;
	mutex_lock(&entry->bar_lock);
	ret = pcie_mmio_rw(entry->bar_start[res->bar], entry->bar_length[res->bar],
			      entry->bar_flags[res->bar], buf, count, ppos, false);
	mutex_unlock(&entry->bar_lock);
	return ret;
}

static ssize_t pciefs_bar_mem_write(struct file *file, const char __user *buf, size_t count,
				    loff_t *ppos)
{
	struct pciefs_res_priv *res = file->private_data;
	struct pciefs_entry *entry;
	ssize_t ret;

	if (!res || !res->entry)
		return -ENODEV;
	entry = res->entry;
	if (res->bar >= PCIE_BAR_COUNT)
		return -EINVAL;
	mutex_lock(&entry->bar_lock);
	ret = pcie_mmio_rw(entry->bar_start[res->bar], entry->bar_length[res->bar],
			      entry->bar_flags[res->bar], (char __user *)buf, count, ppos, true);
	mutex_unlock(&entry->bar_lock);
	return ret;
}

static ssize_t pciefs_bar_io_read(struct file *file, char __user *buf, size_t count,
				  loff_t *ppos)
{
	struct pciefs_res_priv *res = file->private_data;
	struct pciefs_entry *entry;
	ssize_t ret;

	if (!res || !res->entry)
		return -ENODEV;
	entry = res->entry;
	if (res->bar >= PCIE_BAR_COUNT)
		return -EINVAL;
	mutex_lock(&entry->bar_lock);
	ret = pcie_pio_region_rw(entry->bar_start[res->bar], entry->bar_length[res->bar], buf,
				    count, ppos, false);
	mutex_unlock(&entry->bar_lock);
	return ret;
}

static ssize_t pciefs_bar_io_write(struct file *file, const char __user *buf, size_t count,
				   loff_t *ppos)
{
	struct pciefs_res_priv *res = file->private_data;
	struct pciefs_entry *entry;
	ssize_t ret;

	if (!res || !res->entry)
		return -ENODEV;
	entry = res->entry;
	if (res->bar >= PCIE_BAR_COUNT)
		return -EINVAL;
	mutex_lock(&entry->bar_lock);
	ret = pcie_pio_region_rw(entry->bar_start[res->bar], entry->bar_length[res->bar],
				    (char __user *)buf, count, ppos, true);
	mutex_unlock(&entry->bar_lock);
	return ret;
}

static const struct file_operations pciefs_bar_mem_fops = {
	.owner = THIS_MODULE,
	.open = pciefs_bar_open,
	.release = pciefs_bar_release,
	.read = pciefs_bar_mem_read,
	.write = pciefs_bar_mem_write,
	.llseek = default_llseek,
};

static const struct file_operations pciefs_bar_io_fops = {
	.owner = THIS_MODULE,
	.open = pciefs_bar_open,
	.release = pciefs_bar_release,
	.read = pciefs_bar_io_read,
	.write = pciefs_bar_io_write,
	.llseek = default_llseek,
};

/* ---- inode / super helpers ---- */

static struct inode *pciefs_make_inode(struct super_block *sb, umode_t mode)
{
	struct inode *inode = new_inode(sb);

	if (!inode)
		return NULL;
	inode->i_ino = get_next_ino();
	inode->i_mode = mode;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
	inode_set_mtime_to_ts(inode, current_time(inode));
	inode_set_atime_to_ts(inode, inode_get_mtime(inode));
	inode_set_ctime_to_ts(inode, inode_get_mtime(inode));
#else
	inode->i_atime = inode->i_mtime = inode->i_ctime = current_time(inode);
#endif
	return inode;
}

/* 6.16+: lookup_one_len() became lookup_noperm(struct qstr *, ...). */
static struct dentry *pciefs_lookup(struct dentry *parent, const char *name)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
	struct qstr qname = QSTR(name);

	return lookup_noperm(&qname, parent);
#else
	return lookup_one_len(name, parent, strlen(name));
#endif
}

static struct dentry *pciefs_create_file(struct dentry *parent, const char *name,
					 umode_t mode, const struct file_operations *fops,
					 void *private)
{
	struct dentry *dentry;
	struct inode *inode;

	inode_lock(d_inode(parent));
	dentry = pciefs_lookup(parent, name);
	if (IS_ERR(dentry)) {
		inode_unlock(d_inode(parent));
		return dentry;
	}
	if (d_really_is_positive(dentry)) {
		dput(dentry);
		inode_unlock(d_inode(parent));
		return ERR_PTR(-EEXIST);
	}

	inode = pciefs_make_inode(parent->d_sb, S_IFREG | mode);
	if (!inode) {
		dput(dentry);
		inode_unlock(d_inode(parent));
		return ERR_PTR(-ENOMEM);
	}
	inode->i_fop = fops;
	inode->i_private = private;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 0, 0)
	d_make_persistent(dentry, inode);
#else
	d_instantiate(dentry, inode);
	dget(dentry);
#endif
	inode_unlock(d_inode(parent));
	return dentry;
}

static struct dentry *pciefs_create_dir(struct dentry *parent, const char *name)
{
	struct dentry *dentry;
	struct inode *inode;

	inode_lock(d_inode(parent));
	dentry = pciefs_lookup(parent, name);
	if (IS_ERR(dentry)) {
		inode_unlock(d_inode(parent));
		return dentry;
	}
	if (d_really_is_positive(dentry)) {
		dput(dentry);
		inode_unlock(d_inode(parent));
		return ERR_PTR(-EEXIST);
	}

	inode = pciefs_make_inode(parent->d_sb, S_IFDIR | 0555);
	if (!inode) {
		dput(dentry);
		inode_unlock(d_inode(parent));
		return ERR_PTR(-ENOMEM);
	}
	inode->i_op = &simple_dir_inode_operations;
	inode->i_fop = &simple_dir_operations;
	inc_nlink(inode);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 0, 0)
	d_make_persistent(dentry, inode);
#else
	d_instantiate(dentry, inode);
	dget(dentry);
#endif
	inc_nlink(d_inode(parent));
	inode_unlock(d_inode(parent));
	return dentry;
}

static void pciefs_remove_dentry(struct dentry *dentry)
{
	struct dentry *parent;

	if (!dentry)
		return;

	parent = dentry->d_parent;
	inode_lock(d_inode(parent));
	if (simple_positive(dentry)) {
		dget(dentry);
		simple_unlink(d_inode(parent), dentry);
		d_delete(dentry);
		dput(dentry);
	}
	inode_unlock(d_inode(parent));
#if LINUX_VERSION_CODE < KERNEL_VERSION(7, 0, 0)
	dput(dentry); /* drop creator ref; 7.0+ simple_unlink uses d_make_discardable */
#endif
}

static void pciefs_remove_dir(struct dentry *dentry)
{
	struct dentry *parent;

	if (!dentry)
		return;

	parent = dentry->d_parent;
	inode_lock(d_inode(parent));
	if (simple_positive(dentry)) {
		dget(dentry);
		simple_rmdir(d_inode(parent), dentry);
		d_delete(dentry);
		dput(dentry);
	}
	inode_unlock(d_inode(parent));
#if LINUX_VERSION_CODE < KERNEL_VERSION(7, 0, 0)
	dput(dentry);
#endif
}

static const struct super_operations pciefs_super_ops = {
	.statfs = simple_statfs,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 0, 0)
	.drop_inode = inode_just_drop,
#else
	.drop_inode = generic_delete_inode,
#endif
};

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 0, 0)
static int pciefs_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct inode *inode;

	(void)fc;
#else
static int pciefs_fill_super(struct super_block *sb, void *data, int silent)
{
	struct inode *inode;

	(void)data;
	(void)silent;
#endif

	sb->s_blocksize = PAGE_SIZE;
	sb->s_blocksize_bits = PAGE_SHIFT;
	sb->s_magic = PCIEFS_MAGIC;
	sb->s_op = &pciefs_super_ops;
	sb->s_time_gran = 1;

	inode = pciefs_make_inode(sb, S_IFDIR | 0555);
	if (!inode)
		return -ENOMEM;
	inode->i_op = &simple_dir_inode_operations;
	inode->i_fop = &simple_dir_operations;
	/* directory nlink starts at 2 (. and ..) */
	set_nlink(inode, 2);

	sb->s_root = d_make_root(inode);
	if (!sb->s_root)
		return -ENOMEM;
	return 0;
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 0, 0)
static int pciefs_get_tree(struct fs_context *fc)
{
	/* One shared superblock so kern_mount and /dev/pcie see the same tree. */
	return get_tree_single(fc, pciefs_fill_super);
}

static const struct fs_context_operations pciefs_context_ops = {
	.get_tree = pciefs_get_tree,
};

static int pciefs_init_fs_context(struct fs_context *fc)
{
	fc->ops = &pciefs_context_ops;
	return 0;
}
#else
static struct dentry *pciefs_mount(struct file_system_type *fs_type, int flags,
				   const char *dev_name, void *data)
{
	(void)dev_name;
	/* One shared superblock so kern_mount and /dev/pcie see the same tree. */
	return mount_single(fs_type, flags, data, pciefs_fill_super);
}
#endif

/*
 * owner stays NULL so a mount of /dev/pcie does not pin the module. Open file
 * ops still use THIS_MODULE, so open handles keep the module busy. That lets
 * rmmod run while the tree is mounted (no open files) and pciefs_exit()
 * can tear down /dev/pcie itself.
 */
static struct file_system_type pciefs_fs_type = {
	.owner = NULL,
	.name = "pciefs",
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 0, 0)
	.init_fs_context = pciefs_init_fs_context,
	.kill_sb = kill_anon_super,
#else
	.mount = pciefs_mount,
	.kill_sb = kill_litter_super,
#endif
};

/* ---- entry lifecycle ---- */

static struct pciefs_entry *pciefs_find_locked(const char *name)
{
	struct pciefs_entry *entry;

	list_for_each_entry(entry, &pciefs_entries, list) {
		if (!strcmp(entry->name, name))
			return entry;
	}
	return NULL;
}

static void pciefs_destroy_owned_files(struct pciefs_entry *entry)
{
	int i;

	for (i = 0; i < PCIE_BAR_COUNT; i++) {
		if (entry->f_resource[i]) {
			pciefs_remove_dentry(entry->f_resource[i]);
			entry->f_resource[i] = NULL;
		}
		if (entry->f_resource_wc[i]) {
			pciefs_remove_dentry(entry->f_resource_wc[i]);
			entry->f_resource_wc[i] = NULL;
		}
	}
	if (entry->f_ctl) {
		pciefs_remove_dentry(entry->f_ctl);
		entry->f_ctl = NULL;
	}
}

static void pciefs_destroy_bar_files(struct pciefs_entry *entry)
{
	int i;

	for (i = 0; i < PCIE_BAR_COUNT; i++) {
		if (entry->f_bar_mem[i]) {
			pciefs_remove_dentry(entry->f_bar_mem[i]);
			entry->f_bar_mem[i] = NULL;
		}
		if (entry->f_bar_io[i]) {
			pciefs_remove_dentry(entry->f_bar_io[i]);
			entry->f_bar_io[i] = NULL;
		}
	}
}

static void pciefs_destroy_entry(struct pciefs_entry *entry)
{
	pciefs_destroy_owned_files(entry);
	pciefs_destroy_bar_files(entry);
	pciefs_remove_dentry(entry->f_config);
	pciefs_remove_dentry(entry->f_class);
	pciefs_remove_dentry(entry->f_device);
	pciefs_remove_dentry(entry->f_vendor);
	pciefs_remove_dir(entry->dir);
	entry->f_config = entry->f_class = entry->f_device = entry->f_vendor = NULL;
	entry->dir = NULL;
	if (entry->pdev) {
		pci_dev_put(entry->pdev);
		entry->pdev = NULL;
	}
	list_del(&entry->list);
	kfree(entry);
}

static void pciefs_record_bars(struct pciefs_entry *entry)
{
	struct pci_dev *pdev = entry->pdev;
	bool upper = false;
	u16 cmd;
	int i;

	/*
	 * Enable decode so BAR r/w works without binding a pci_driver. This does
	 * not request regions or claim the function.
	 */
	if (!pci_read_config_word(pdev, PCI_COMMAND, &cmd)) {
		u16 want = cmd | PCI_COMMAND_MEMORY | PCI_COMMAND_IO;

		if (want != cmd)
			pci_write_config_word(pdev, PCI_COMMAND, want);
	}

	for (i = 0; i < PCIE_BAR_COUNT; i++) {
		unsigned long flags;
		u32 out = 0;

		if (upper) {
			entry->bar_flags[i] = PCIE_BAR_UPPER;
			entry->bar_start[i] = 0;
			entry->bar_length[i] = 0;
			upper = false;
			continue;
		}

		flags = pci_resource_flags(pdev, i);
		entry->bar_start[i] = pci_resource_start(pdev, i);
		entry->bar_length[i] = pci_resource_len(pdev, i);
		if (!flags || !entry->bar_length[i]) {
			entry->bar_flags[i] = PCIE_BAR_UNIMPLEMENTED;
			entry->bar_start[i] = 0;
			entry->bar_length[i] = 0;
			continue;
		}

		if (flags & IORESOURCE_IO)
			out |= PCIE_BAR_IO;
		if (flags & IORESOURCE_MEM)
			out |= PCIE_BAR_MEM;
		if (flags & IORESOURCE_MEM_64)
			out |= PCIE_BAR_64;
		if (flags & IORESOURCE_PREFETCH)
			out |= PCIE_BAR_PREFETCH;
		if (flags & IORESOURCE_READONLY)
			out |= PCIE_BAR_READONLY;
		entry->bar_flags[i] = out;

		if ((flags & IORESOURCE_MEM) && (flags & IORESOURCE_MEM_64))
			upper = true;
	}
}

static int pciefs_create_access_files(struct pciefs_entry *entry)
{
	int i;

	entry->f_ctl = pciefs_create_file(entry->dir, "ctl", 0600, &pciefs_ctl_fops, entry);
	if (IS_ERR(entry->f_ctl)) {
		int ret = PTR_ERR(entry->f_ctl);

		entry->f_ctl = NULL;
		return ret;
	}

	for (i = 0; i < PCIE_BAR_COUNT; i++) {
		char name[16];

		if (!entry->bar_length[i])
			continue;
		if (entry->bar_flags[i] & (PCIE_BAR_UNIMPLEMENTED | PCIE_BAR_UPPER))
			continue;

		entry->bar_priv[i].entry = entry;
		entry->bar_priv[i].bar = i;
		entry->bar_priv[i].write_combine = false;

		if (entry->bar_flags[i] & PCIE_BAR_MEM) {
			entry->res_priv[i].entry = entry;
			entry->res_priv[i].bar = i;
			entry->res_priv[i].write_combine = false;
			snprintf(name, sizeof(name), "resource%d", i);
			entry->f_resource[i] = pciefs_create_file(entry->dir, name, 0600,
								  &pciefs_resource_fops,
								  &entry->res_priv[i]);
			if (IS_ERR(entry->f_resource[i])) {
				int ret = PTR_ERR(entry->f_resource[i]);

				entry->f_resource[i] = NULL;
				return ret;
			}
			i_size_write(d_inode(entry->f_resource[i]), entry->bar_length[i]);

			/*
			 * Write-combine is only for prefetchable BARs. Non-prefetchable
			 * regions (e.g. GPU BAR5 doorbells/registers) stay uncached:
			 * resourceN only, no resourceN_wc.
			 */
			if (entry->bar_flags[i] & PCIE_BAR_PREFETCH) {
				entry->res_priv_wc[i].entry = entry;
				entry->res_priv_wc[i].bar = i;
				entry->res_priv_wc[i].write_combine = true;
				snprintf(name, sizeof(name), "resource%d_wc", i);
				entry->f_resource_wc[i] = pciefs_create_file(entry->dir, name, 0600,
									     &pciefs_resource_fops,
									     &entry->res_priv_wc[i]);
				if (IS_ERR(entry->f_resource_wc[i])) {
					int ret = PTR_ERR(entry->f_resource_wc[i]);

					entry->f_resource_wc[i] = NULL;
					return ret;
				}
				i_size_write(d_inode(entry->f_resource_wc[i]),
					     entry->bar_length[i]);
			}

			snprintf(name, sizeof(name), "bar%d_mem", i);
			entry->f_bar_mem[i] = pciefs_create_file(entry->dir, name, 0600,
								 &pciefs_bar_mem_fops,
								 &entry->bar_priv[i]);
			if (IS_ERR(entry->f_bar_mem[i])) {
				int ret = PTR_ERR(entry->f_bar_mem[i]);

				entry->f_bar_mem[i] = NULL;
				return ret;
			}
			i_size_write(d_inode(entry->f_bar_mem[i]), entry->bar_length[i]);
		}

		if (entry->bar_flags[i] & PCIE_BAR_IO) {
			snprintf(name, sizeof(name), "bar%d_io", i);
			entry->f_bar_io[i] = pciefs_create_file(entry->dir, name, 0600,
								&pciefs_bar_io_fops,
								&entry->bar_priv[i]);
			if (IS_ERR(entry->f_bar_io[i])) {
				int ret = PTR_ERR(entry->f_bar_io[i]);

				entry->f_bar_io[i] = NULL;
				return ret;
			}
			i_size_write(d_inode(entry->f_bar_io[i]), entry->bar_length[i]);
		}
	}
	return 0;
}

static int pciefs_populate_base(struct pciefs_entry *entry)
{
	int ret;

	entry->dir = pciefs_create_dir(pciefs_root, entry->name);
	if (IS_ERR(entry->dir))
		return PTR_ERR(entry->dir);

	entry->f_vendor = pciefs_create_file(entry->dir, "vendor", 0444, &pciefs_vendor_fops,
					     entry);
	if (IS_ERR(entry->f_vendor))
		return PTR_ERR(entry->f_vendor);

	entry->f_device = pciefs_create_file(entry->dir, "device", 0444, &pciefs_device_fops,
					     entry);
	if (IS_ERR(entry->f_device))
		return PTR_ERR(entry->f_device);

	entry->f_class = pciefs_create_file(entry->dir, "class", 0444, &pciefs_class_fops, entry);
	if (IS_ERR(entry->f_class))
		return PTR_ERR(entry->f_class);

	entry->f_config = pciefs_create_file(entry->dir, "config", 0600, &pciefs_config_fops,
					     entry);
	if (IS_ERR(entry->f_config))
		return PTR_ERR(entry->f_config);

	pciefs_record_bars(entry);
	ret = pciefs_create_access_files(entry);
	if (ret)
		return ret;

	return 0;
}

static int pciefs_add_pdev(struct pci_dev *pdev)
{
	struct pciefs_entry *entry;
	char name[PCIE_NAME_LEN];
	int ret;

	if (!pciefs_root)
		return -ENODEV;

	if (strscpy(name, pci_name(pdev), sizeof(name)) < 0)
		return -ENAMETOOLONG;

	mutex_lock(&pciefs_lock);
	if (pciefs_find_locked(name)) {
		mutex_unlock(&pciefs_lock);
		return 0;
	}

	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry) {
		mutex_unlock(&pciefs_lock);
		return -ENOMEM;
	}

	entry->pdev = pci_dev_get(pdev);
	strscpy(entry->name, name, sizeof(entry->name));
	entry->hdr_type = pdev->hdr_type & 0x7f;
	entry->cfg_size = pdev->cfg_size ? pdev->cfg_size : 256;
	entry->allow_bar_write = allow_bar_cfg_write;
	mutex_init(&entry->bar_lock);

	ret = pciefs_populate_base(entry);
	if (ret) {
		/* best-effort cleanup of partial create */
		pciefs_destroy_owned_files(entry);
		pciefs_destroy_bar_files(entry);
		if (!IS_ERR_OR_NULL(entry->f_config))
			pciefs_remove_dentry(entry->f_config);
		if (!IS_ERR_OR_NULL(entry->f_class))
			pciefs_remove_dentry(entry->f_class);
		if (!IS_ERR_OR_NULL(entry->f_device))
			pciefs_remove_dentry(entry->f_device);
		if (!IS_ERR_OR_NULL(entry->f_vendor))
			pciefs_remove_dentry(entry->f_vendor);
		if (!IS_ERR_OR_NULL(entry->dir))
			pciefs_remove_dir(entry->dir);
		pci_dev_put(entry->pdev);
		kfree(entry);
		mutex_unlock(&pciefs_lock);
		return ret;
	}

	list_add_tail(&entry->list, &pciefs_entries);
	mutex_unlock(&pciefs_lock);
	return 0;
}

static int pciefs_add_bus_dev(struct device *dev, void *data)
{
	struct pci_dev *pdev;

	(void)data;
	pdev = to_pci_dev(dev);
	return pciefs_add_pdev(pdev);
}

static int pciefs_bus_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	struct device *dev = data;
	struct pci_dev *pdev;
	struct pciefs_entry *entry;
	char name[PCIE_NAME_LEN];

	(void)nb;
	if (!dev_is_pci(dev))
		return NOTIFY_DONE;

	pdev = to_pci_dev(dev);
	switch (action) {
	case BUS_NOTIFY_ADD_DEVICE:
		pciefs_add_pdev(pdev);
		break;
	case BUS_NOTIFY_REMOVED_DEVICE:
		if (strscpy(name, pci_name(pdev), sizeof(name)) < 0)
			break;
		mutex_lock(&pciefs_lock);
		entry = pciefs_find_locked(name);
		if (entry && !entry->owned)
			pciefs_destroy_entry(entry);
		mutex_unlock(&pciefs_lock);
		break;
	default:
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block pciefs_bus_nb = {
	.notifier_call = pciefs_bus_notify,
};

int pciefs_bind_owned(struct pcie_dev *tdev)
{
	struct pciefs_entry *entry;
	int ret;

	if (!tdev)
		return -EINVAL;

	/* Ensure the enumeration directory (and ctl/resource/bar files) exists. */
	ret = pciefs_add_pdev(tdev->pdev);
	if (ret)
		return ret;

	mutex_lock(&pciefs_lock);
	entry = pciefs_find_locked(tdev->name);
	if (!entry) {
		mutex_unlock(&pciefs_lock);
		return -ENODEV;
	}
	if (entry->owned) {
		mutex_unlock(&pciefs_lock);
		return -EBUSY;
	}

	/* ctl / resourceN / barN_* already exist from enumeration. */
	entry->owned = tdev;
	entry->cfg_size = tdev->cfg_size;
	entry->hdr_type = tdev->hdr_type;
	entry->allow_bar_write = tdev->allow_bar_write;
	mutex_unlock(&pciefs_lock);
	return 0;
}

void pciefs_unbind_owned(struct pcie_dev *tdev)
{
	struct pciefs_entry *entry;

	if (!tdev)
		return;

	mutex_lock(&pciefs_lock);
	entry = pciefs_find_locked(tdev->name);
	if (entry && entry->owned == tdev)
		entry->owned = NULL;
	mutex_unlock(&pciefs_lock);
}

/* ---- mount helpers ---- */

static int pciefs_ensure_mountpoint(void)
{
	static char *argv_mkdir[] = { "/bin/mkdir", "-p", "/dev/pcie", NULL };
	static char *envp[] = { "HOME=/", "PATH=/sbin:/bin:/usr/sbin:/usr/bin", NULL };
	int ret;

	ret = call_usermodehelper(argv_mkdir[0], argv_mkdir, envp, UMH_WAIT_PROC);
	if (ret)
		pr_warn("pcie_drv: mkdir /dev/pcie returned %d\n", ret);
	return 0;
}

static int pciefs_mount_on_dev(void)
{
	static char *argv_mount[] = { "/bin/mount", "-t", "pciefs", "none", "/dev/pcie", NULL };
	static char *envp[] = { "HOME=/", "PATH=/sbin:/bin:/usr/sbin:/usr/bin", NULL };
	int ret;

	pciefs_ensure_mountpoint();
	ret = call_usermodehelper(argv_mount[0], argv_mount, envp, UMH_WAIT_PROC);
	if (ret) {
		pr_warn("pcie_drv: mount pciefs on /dev/pcie returned %d; run: mount -t pciefs none /dev/pcie\n",
			ret);
		return ret;
	}
	pciefs_mounted_on_dev = true;
	return 0;
}

static bool pciefs_dev_is_ours(void)
{
	struct path path;
	bool ours = false;

	if (kern_path("/dev/pcie", LOOKUP_FOLLOW, &path))
		return false;
	ours = (path.dentry == path.mnt->mnt_root &&
		path.mnt->mnt_sb &&
		path.mnt->mnt_sb->s_magic == PCIEFS_MAGIC);
	path_put(&path);
	return ours;
}

static void pciefs_umount_on_dev(void)
{
	static char *argv_umount[] = { "/bin/umount", "-l", "/dev/pcie", NULL };
	static char *argv_rmdir[] = { "/bin/rmdir", "/dev/pcie", NULL };
	static char *envp[] = { "HOME=/", "PATH=/sbin:/bin:/usr/sbin:/usr/bin", NULL };
	int ret;

	/*
	 * Always tear down the visible mount if present. Do not rely only on
	 * pciefs_mounted_on_dev: a manual "mount -t pciefs" must still go away
	 * on rmmod.
	 */
	if (pciefs_mounted_on_dev || pciefs_dev_is_ours()) {
		ret = call_usermodehelper(argv_umount[0], argv_umount, envp, UMH_WAIT_PROC);
		if (ret)
			pr_warn("pcie_drv: umount /dev/pcie returned %d\n", ret);
	}
	pciefs_mounted_on_dev = false;

	/* Remove the mountpoint directory created at load. */
	ret = call_usermodehelper(argv_rmdir[0], argv_rmdir, envp, UMH_WAIT_PROC);
	if (ret)
		pr_debug("pcie_drv: rmdir /dev/pcie returned %d\n", ret);
}

int pciefs_init(void)
{
	int ret;

	ret = register_filesystem(&pciefs_fs_type);
	if (ret)
		return ret;

	pciefs_mnt = kern_mount(&pciefs_fs_type);
	if (IS_ERR(pciefs_mnt)) {
		ret = PTR_ERR(pciefs_mnt);
		pciefs_mnt = NULL;
		unregister_filesystem(&pciefs_fs_type);
		return ret;
	}
	pciefs_root = pciefs_mnt->mnt_root;

	/* Prefer a visible mount at /dev/pcie for the simple file UX. */
	pciefs_mount_on_dev();

	ret = bus_register_notifier(&pci_bus_type, &pciefs_bus_nb);
	if (ret)
		goto err_mount;

	ret = bus_for_each_dev(&pci_bus_type, NULL, NULL, pciefs_add_bus_dev);
	if (ret)
		pr_warn("pcie_drv: initial PCI walk returned %d\n", ret);

	pr_info("pcie_drv: pciefs ready at /dev/pcie\n");
	return 0;

err_mount:
	pciefs_umount_on_dev();
	kern_unmount(pciefs_mnt);
	pciefs_mnt = NULL;
	pciefs_root = NULL;
	unregister_filesystem(&pciefs_fs_type);
	return ret;
}

void pciefs_exit(void)
{
	struct pciefs_entry *entry, *tmp;

	bus_unregister_notifier(&pci_bus_type, &pciefs_bus_nb);

	mutex_lock(&pciefs_lock);
	list_for_each_entry_safe(entry, tmp, &pciefs_entries, list)
		pciefs_destroy_entry(entry);
	mutex_unlock(&pciefs_lock);

	pciefs_umount_on_dev();
	if (pciefs_mnt) {
		kern_unmount(pciefs_mnt);
		pciefs_mnt = NULL;
		pciefs_root = NULL;
	}
	unregister_filesystem(&pciefs_fs_type);
}
