/* writeckpt.c */
#include <ucontext.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <errno.h>

#include "xnd/xnd.h"
#include "writeckpt.h"
#include "ckptfile.h"
#include "vm-common.h"
#include "util/io.h"
#include "util/env.h"
#include "util/log.h"
#include "util/compress.h"
#include "common/xunistd.h"

static inline int write_vm_page (int, struct xnd_vm_page *);
static int write_vm_dirty_page_range (int, mach_vm_address_t, unsigned int,
                                      unsigned int *, unsigned int *)
  __nonnull__ ((4, 5)) __noinline;
static int write_vm_region_dirty (int, struct xnd_vm_region *);
static int write_vm_region_all_pages (int, struct xnd_vm_region *);

extern uint64_t xnd_epoch;
extern uint32_t xnd_pid;

/* Serialize xnd_vm_page struct and page contents to checkpoint file. */
static inline int
write_vm_page (int fd, struct xnd_vm_page *page)
{
  int ret = 0;
  ssize_t bytes;

  bytes = writeall (fd, page, sizeof (*page));
  if (bytes != sizeof (*page))
    {
      ret = -1;
      goto out;
    }

  bytes = writeall (fd, (void *) page->addr, VM_PAGE_SIZE);
  if (bytes != VM_PAGE_SIZE)
    ret = -1;

 out:
  if (ret != 0)
    XND_VM_ERROR ("Failed to write page\n", page);

  return ret;
}

__noinline
static int
write_vm_dirty_page_range (int fd, mach_vm_address_t addr,
                           unsigned int npages,
                           unsigned int *pages_dirtied,
                           unsigned int *pages_swapped_out)
{
  int *vec;
  kern_return_t kr;
  struct xnd_vm_page page;
  unsigned int ndirty = 0, nswapped = 0;
  mach_vm_size_t count = npages, size = npages * VM_PAGE_SIZE;

  /* Allocate buffer large enough to query all pages in [start,end)
     with mach_vm_page_range_query. */
  vec = alloca (npages * sizeof (int));

  kr = mach_vm_page_range_query (mach_task_self (), addr, size,
                                 (mach_vm_address_t) vec,
                                 (mach_vm_size_t *) &count);
  if (kr != KERN_SUCCESS)
    {
      xnd_error ("mach_vm_page_range_query: %s\n", mach_error_string (kr));
      return -1;
    }

  /* count is an in/out parameter to mach_vm_page_range_query; Ensure
     that the kernel returned query information for all pages. */
  xnd_assert (count == npages);

  for (unsigned int k = 0; k < npages; k++)
    {
      bool write_page = false;
      if ((vec[k] & VM_PAGE_QUERY_PAGE_DIRTY) != 0)
        {
          /* Dirty and paged out should be mutually exclusive. */
          xnd_assert ((vec[k] & VM_PAGE_QUERY_PAGE_PAGED_OUT) == 0);
          ndirty++;
          write_page = true;
        }
      else if ((vec[k] & VM_PAGE_QUERY_PAGE_PAGED_OUT) != 0)
        {
          nswapped++;
          write_page = true;
        }
      if (write_page)
        {
          /* Serialize the page struct and page contents if the kernel
             returned that the page was dirty or paged out. */
          page.offset = k * VM_PAGE_SIZE;
          page.addr = addr + page.offset;
          if (write_vm_page (fd, &page) != 0)
            return -1;
        }
    }

  *pages_dirtied = ndirty;
  *pages_swapped_out = nswapped;

  return 0;
}

/* Serialize xnd_vm_region struct and vm page contents for pages
   within the region that have been modified. Pages that have not
   been modified are not saved. */
static int
write_vm_region_dirty (int fd, struct xnd_vm_region *region)
{
  int ret = 0;
  ssize_t bytes;
  long seek_before, seek_after;
  unsigned int ndirty, nswapped;

  if ((region->prot & VM_PROT_EXECUTE) != 0)
    XND_VM_ERROR ("Region is executable", region);
  if ((region->prot & VM_PROT_READ) == 0)
    {
      /* Make the region readable. */
      vm_prot_t prot = region->prot | VM_PROT_READ;
      if (xnd_vm_region_protect (region, false, prot) != 0)
        {
          XND_VM_ERROR ("Failed to make region readable", region);
          return -1;
        }
    }

  xnd_assert ((region->size % VM_PAGE_SIZE) == 0);

  /* Save current offset into checkpoint file and write the region
     structure. Before returning, seek back to this saved offset so
     pages_dirtied and pages_swapped_out can be updated. */
  seek_after = seek_before = xlseek (fd, 0, SEEK_CUR);
  bytes = writeall (fd, region, sizeof (*region));
  if (bytes != sizeof (*region))
    {
      ret = -1;
      goto out;
    }

  seek_after += sizeof (*region);
  region->pages_dirtied = 0;
  region->pages_swapped_out = 0;

  /* Let write_vm_dirty_page_range handle at most 1024 pages at time,
     limiting its alloca usage to 4096 bytes. */
  const size_t page_step = 1024;
  const size_t page_total = region->size / VM_PAGE_SIZE;
  for (size_t i = 0; i < page_total; i += page_step)
    {
      unsigned int n = min (page_step, page_total - i);
      mach_vm_address_t addr = region->addr + i * VM_PAGE_SIZE;

      ret = write_vm_dirty_page_range (fd, addr, n, &ndirty, &nswapped);
      if (ret != 0)
        goto out;

      region->pages_dirtied += ndirty;
      region->pages_swapped_out += nswapped;

      seek_after += (sizeof (struct xnd_vm_page) + VM_PAGE_SIZE)
        * (ndirty + nswapped);
    }

  /* Restore file offset where the xnd_vm_region was first serialized
     in order to update pages_dirtied and pages_swapped_out. */
  xlseek (fd, seek_before, SEEK_SET);
  bytes = writeall (fd, region, sizeof (*region));
  if (bytes != sizeof (*region))
    ret = -1;

 out:
  if ((region->prot & VM_PROT_READ) == 0)
    {
      /* If region was made temporarily readable, restore its
         protections from before we made it readable. */
      if (xnd_vm_region_protect (region, false, region->prot) != 0)
        XND_VM_ERROR ("Failed to restore region protection", region);
    }

  xlseek (fd, seek_after, SEEK_SET);
  return ret;
}

/* Attempt to write the contents of each page within the given
   memory region to the checkpoint file. */
static int
write_vm_region_all_pages (int fd, struct xnd_vm_region *region)
{
  off_t seek;
  char *addr;
  ssize_t bytes;
  size_t npages = region->size / VM_PAGE_SIZE;

  seek = xlseek (fd, 0, SEEK_CUR);
  for (size_t p = 0; p < npages; p++)
    {
      addr = (char *) region->addr + p * VM_PAGE_SIZE;
      bytes = writeall (fd, addr, VM_PAGE_SIZE);
      if (bytes != VM_PAGE_SIZE)
        {
          /* If the failed write was a partial write, seek back to the
             old file offset so the partial write can be ignored. */
          if (bytes != 0)
            xlseek (fd, seek - bytes, SEEK_SET);

          /* Return the number of pages that were written. */
          return p;
        }
      seek += VM_PAGE_SIZE;
    }

  /* All pages were written successfully. */
  return npages;
}

int
write_vm_region (int fd, struct xnd_vm_region *region)
{
  ssize_t bytes;
  off_t before, after;
  int npages, ret = 0;
  const mach_vm_size_t region_size = region->size;

  if ((region->zero_filled = zerofill_region_p (region)))
    {
      /* For zero-filled regions, serialize the xnd_vm_region struct
         only; No data has to be serialized. */
      bytes = writeall (fd, region, sizeof (*region));
      return bytes == sizeof (*region) ? 0 : -1;
    }

  if ((region->dirty_only = dirty_page_only_p (region)))
    {
      /* Save only dirty pages for the current memory region if
         the size that would be used to save dirty pages is less than
         size required to save the entire region. */
      const size_t cost = (sizeof (struct xnd_vm_page) + VM_PAGE_SIZE)
        * (region->pages_dirtied + region->pages_swapped_out);
      if (cost < region->size + sizeof (*region))
        return write_vm_region_dirty (fd, region);

      /* Override decision to only saved dirty pages. */
      region->dirty_only = 0;
    }

  /* Save the current file position in order to correct serialized
     xnd_vm_region if necessary. */
  before = xlseek (fd, 0, SEEK_CUR);

  /* Serialize xnd_vm_region struct. */
  bytes = writeall (fd, region, sizeof (*region));
  if (bytes != sizeof (*region))
    {
      XND_VM_ERROR ("Failed to write xnd_vm_region", region);
      return -1;
    }

  /* Make the region readable if necessary. */
  if ((region->prot & VM_PROT_READ) == 0)
    {
      vm_prot_t prot = region->prot | VM_PROT_READ;
      if (xnd_vm_region_protect (region, false, prot) != 0)
        return -1;
    }

  npages = write_vm_region_all_pages (fd, region);
  if (npages == region->size / VM_PAGE_SIZE)
    /* All pages were written successfully. */
    goto out;

  /* If some pages could not be written successfully, correct the
     serialized xnd_vm_region's size to reflect how many bytes could
     be written by write_vm_region_all_pages. Save current file
     position and seek to position where the xnd_vm_region struct
     was written. */
  after = xlseek (fd, 0, SEEK_CUR);
  if (lseek (fd, before, SEEK_SET) < 0)
    {
      xnd_perror ("lseek");
      ret = -1;
      goto out;
    }

  region->size = npages * VM_PAGE_SIZE;
  bytes = writeall (fd, region, sizeof (*region));
  if (bytes != sizeof (*region))
    {
      XND_VM_ERROR ("Failed to update vm region size", region);
      ret = -1;
      goto out;
    }

  /* Restore file position past the last page that was written
     by write_vm_region_all_pages. */
  if (lseek (fd, after, SEEK_SET) < 0)
    {
      xnd_perror ("lseek");
      ret = -1;
    }

out:
  /* Restore old memory protections if the region was not
     originally readable. */
  if ((region->prot & VM_PROT_READ) == 0)
    {
      region->size = region_size;
      if (xnd_vm_region_protect (region, false, region->prot) != 0)
        XND_VM_ERROR ("Failed to restore vm protection", region);
    }

  return ret;
}

int
write_context (int fd, ucontext_t *uctx)
{
  if (writeall (fd, uctx, sizeof (*uctx)) != sizeof (*uctx))
    return -1;

  return 0;
}

int
write_ckpt (struct xnd_ckpt_header *header, enum xnd_ckpt_entry *entries,
            struct xnd_vm_region *regions, ucontext_t *uctx)
{
  int fd = -1, dirfd = -1;
  ssize_t bytes;
  bool use_zlib;
  char ckptfile[XND_CKPTFILE_MAXLEN];
  struct xnd_vm_region *region = regions;

  use_zlib = env_use_zlib_compression ();
  xnd_ckptfile_name (ckptfile, sizeof (ckptfile), xnd_pid);
  dirfd = xnd_ckptdir_open (header->xnd_uuid, xnd_epoch);
  if (dirfd < 0)
    {
      xnd_error ("Failed to open checkpoint directory\n");
      goto bad;
    }

  fd = xnd_ckptfile_create (dirfd, ckptfile);
  if (fd < 0)
    {
      xnd_error ("Failed to create checkpoint file\n");
      goto bad;
    }

  bytes = writeall (fd, header, sizeof (*header));
  if (bytes != sizeof (*header))
    {
      xnd_error ("Failed to write checkpoint header\n");
      goto bad;
    }

  for (uint32_t i = 0; i < header->entry_count; i++)
    {
      bytes = writeall (fd, &entries[i], sizeof (entries[i]));
      if (bytes != sizeof (entries[i]))
        goto bad;

      switch (entries[i])
        {
        case XND_VM_REGION_ENTRY:
          if (write_vm_region (fd, region) != 0)
            {
              XND_VM_ERROR ("Failed to write vm region", region);
              goto bad;
            }
          region++;
          break;
        case XND_UCONTEXT_ENTRY:
          if (write_context (fd, uctx) != 0)
            {
              xnd_error ("Failed to write user context\n");
              goto bad;
            }
          break;
        default:
          xnd_error ("Unrecognized checkpoint entry\n");
          xnd_abort ();
        }
    }

  /* Compress checkpoint file if the option was specified. */
  if (use_zlib)
    if (xnd_compress_ckpt (dirfd, ckptfile) != 0)
      goto bad;

  close (dirfd);
  close (fd);
  return 0;
bad:
  if (dirfd != -1)
    close (dirfd);
  if (fd != -1)
    close (fd);
  return -1;
}
