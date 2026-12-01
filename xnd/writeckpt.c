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

/* Consider page as modified if it is resident and dirty, or if the
   page was swapped out (possibly modified, but kernel won't set
   VM_PAGE_QUERY_PAGE_DIRTY because the page is not resident). */
#define VM_PAGE_MODIFIED(x) \
  (((x) & VM_PAGE_QUERY_PAGE_DIRTY) != 0 \
   || ((x) & VM_PAGE_QUERY_PAGE_PAGED_OUT) != 0)

static inline int write_vm_page (int, struct xnd_vm_page *);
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

/* Serialize xnd_vm_region struct and vm page contents for pages
   within the region that have been modified. Pages that have not
   been modified are not saved. */
static int
write_vm_region_dirty (int fd, struct xnd_vm_region *region)
{
  int *vec;
  kern_return_t kr;
  ssize_t bytes;
  size_t vec_len;
  struct xnd_vm_page page;
  unsigned int npages, nsaved, pages_dirty = 0, pages_paged_out = 0;

  if ((region->prot & VM_PROT_EXECUTE) != 0)
    XND_VM_ERROR ("Region is executable", region);

  xnd_assert ((region->size % VM_PAGE_SIZE) == 0);

  /* Allocate buffer large enough to query every page in the
     current VM region. */
  vec_len = region->size / VM_PAGE_SIZE;
  vec = alloca (vec_len * sizeof (int));

  kr = mach_vm_page_range_query (mach_task_self (), region->addr,
                                 region->size, (mach_vm_address_t) vec,
                                 (mach_vm_size_t *) &vec_len);
  if (kr != KERN_SUCCESS)
    {
      /* mach_vm_page_range_query failed */
      xnd_error ("mach_vm_page_range_query: %s\n", mach_error_string (kr));
      return -1;
    }

  xnd_assert (vec_len == region->size / VM_PAGE_SIZE);
  for (size_t i = 0; i < vec_len; i++)
    {
      if ((vec[i] & VM_PAGE_QUERY_PAGE_DIRTY) != 0)
        pages_dirty++;
      if ((vec[i] & VM_PAGE_QUERY_PAGE_PAGED_OUT) != 0)
        pages_paged_out++;
    }

  region->pages_dirtied = pages_dirty;
  region->pages_swapped_out = pages_paged_out;

  bytes = writeall (fd, region, sizeof (*region));
  if (bytes != sizeof (*region))
    return -1;

  /* Save all dirty or swapped out pages. */
  nsaved = 0;
  npages = pages_dirty + pages_paged_out;
  for (size_t i = 0; i < vec_len && nsaved < npages; i++)
    {
      if (VM_PAGE_MODIFIED (vec[i]))
        {
          nsaved++;
          page.offset = i * VM_PAGE_SIZE;
          page.addr = region->addr + page.offset;
          if (write_vm_page (fd, &page) != 0)
            return -1;
        }
    }

  xnd_assert (nsaved == npages);
  return 0;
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

  if (DIRTY_PAGE_ONLY_P (region))
    {
      /* Save only dirty pages for the current memory region if
         the size that would be used to save dirty pages is less than
         size required to save the entire region. */
      size_t cost = (region->pages_dirtied + region->pages_swapped_out)
        * (sizeof (struct xnd_vm_page) + VM_PAGE_SIZE);
      if (cost < region->size + sizeof (*region))
        {
          region->dirty_only = true;
          return write_vm_region_dirty (fd, region);
        }
      region->dirty_only = false;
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
