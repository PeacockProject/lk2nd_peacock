/*
 * Copyright (c) 2009 Travis Geiselbrecht
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files
 * (the "Software"), to deal in the Software without restriction,
 * including without limitation the rights to use, copy, modify, merge,
 * publish, distribute, sublicense, and/or sell copies of the Software,
 * and to permit persons to whom the Software is furnished to do so,
 * subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
 * CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */
#include <debug.h>
#include <printf.h>
#include <string.h>
#include <compiler.h>
#include <stdlib.h>
#include <stdint.h>
#include <arch.h>
#include <lib/bio.h>
#include <lib/partition.h>

struct chs {
	uint8_t c;
	uint8_t h;
	uint8_t s;
} __PACKED;

struct mbr_part {
	uint8_t status;
	struct chs start;
	uint8_t type;
	struct chs end;
	uint32_t lba_start;
	uint32_t lba_length;
} __PACKED;

#define MBR_PROTECTIVE_TYPE 0xEE
#define GPT_MAX_PARTITIONS 128
#define GPT_MIN_ENTRY_SIZE 128

static uint32_t read_le32(const uint8_t *p)
{
	return ((uint32_t)p[0]) |
	       ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t *p)
{
	return ((uint64_t)read_le32(p)) |
	       ((uint64_t)read_le32(p + 4) << 32);
}

static bool gpt_entry_is_unused(const uint8_t *entry)
{
	int i;

	for (i = 0; i < 16; ++i)
		if (entry[i] != 0)
			return false;

	return true;
}

static int partition_publish_gpt(bdev_t *dev, const char *device)
{
	const uint8_t gpt_sig[] = {'E', 'F', 'I', ' ', 'P', 'A', 'R', 'T'};
	uint64_t entries_lba, first_lba, last_lba;
	uint32_t nentries, entry_size;
	uint64_t entries_offset;
	bnum_t current_block = (bnum_t)-1;
	char subdevice[128];
	int count = 0;
	int err = 0;
	uint32_t i;
	uint8_t *header;
	uint8_t *blk;

	header = malloc(dev->block_size);
	blk = malloc(dev->block_size);
	if (!header || !blk) {
		err = -1;
		goto out;
	}

	err = bio_read(dev, header, dev->block_size, dev->block_size);
	if (err < 0)
		goto out;

	if (memcmp(header, gpt_sig, sizeof(gpt_sig)) != 0) {
		err = -1;
		goto out;
	}

	entry_size = read_le32(header + 84);
	nentries = read_le32(header + 80);
	entries_lba = read_le64(header + 72);

	if (entry_size < GPT_MIN_ENTRY_SIZE || entry_size > dev->block_size) {
		dprintf(INFO, "partition: invalid GPT entry size: %u\n", entry_size);
		err = -1;
		goto out;
	}

	if (nentries > GPT_MAX_PARTITIONS)
		nentries = GPT_MAX_PARTITIONS;

	entries_offset = entries_lba * (uint64_t)dev->block_size;
	for (i = 0; i < nentries; ++i) {
		const uint64_t off = entries_offset + (uint64_t)i * entry_size;
		const bnum_t block = off / dev->block_size;
		const uint32_t boff = off % dev->block_size;
		const uint8_t *entry;
		size_t len;

		if (block >= dev->block_count)
			break;

		if (block != current_block) {
			err = bio_read_block(dev, blk, block, 1);
			if (err < 0)
				goto out;
			current_block = block;
		}

		if (boff + entry_size > dev->block_size) {
			dprintf(INFO, "partition: unsupported GPT entry crossing block boundary\n");
			continue;
		}

		entry = blk + boff;
		if (gpt_entry_is_unused(entry))
			continue;

		first_lba = read_le64(entry + 32);
		last_lba = read_le64(entry + 40);
		if (first_lba > last_lba || last_lba >= dev->block_count)
			continue;

		len = (size_t)(last_lba - first_lba + 1);
		snprintf(subdevice, sizeof(subdevice), "%sp%u", device, i);
		err = bio_publish_subdevice(device, subdevice, (bnum_t)first_lba, len);
		if (err < 0) {
			dprintf(INFO, "error publishing GPT subdevice '%s'\n", subdevice);
			continue;
		}

		count++;
	}

	err = count;

out:
	free(header);
	free(blk);
	return err;
}

static status_t validate_mbr_partition(bdev_t *dev, const struct mbr_part *part)
{
	/* check for invalid types */
	if (part->type == 0)
		return -1;
	/* check for invalid status */
	if (part->status != 0x80 && part->status != 0x00)
		return -1;

	/* make sure the range fits within the device */
	if (part->lba_start >= dev->block_count)
		return -1;
	if ((part->lba_start + part->lba_length) > dev->block_count)
		return -1;

	/* that's about all we can do, MBR has no other good way to see if it's valid */

	return 0;
}

int partition_publish(const char *device, off_t offset)
{
	int err = 0;
	int count = 0;
	bool has_gpt = false;

	// clear any partitions that may have already existed
	partition_unpublish(device);

	bdev_t *dev = bio_open(device);
	if (!dev) {
		printf("partition_publish: unable to open device\n");
		return -1;
	}

	// get a dma aligned and padded block to read info
	STACKBUF_DMA_ALIGN(buf, dev->block_size);
	
	/* sniff for MBR partition types */
	do {
		int i;

		err = bio_read(dev, buf, offset, 512);
		if (err < 0)
			goto err;

		/* look for the aa55 tag */
		if (buf[510] != 0x55 || buf[511] != 0xaa)
			break;

		/* see if a partition table makes sense here */
		struct mbr_part part[4];
		memcpy(part, buf + 446, sizeof(part));

#if DEBUGLEVEL >= SPEW
		dprintf(SPEW, "mbr partition table dump:\n");
		for (i=0; i < 4; i++) {
			dprintf(SPEW, "\t%i: status 0x%hhx, type 0x%hhx, start 0x%x, len 0x%x\n", i, part[i].status, part[i].type, part[i].lba_start, part[i].lba_length);
		}
#endif

		/* validate each of the partition entries */
		for (i=0; i < 4; i++) {
			if (part[i].type == MBR_PROTECTIVE_TYPE)
				has_gpt = true;

			if (validate_mbr_partition(dev, &part[i]) >= 0) {
				// publish it
				char subdevice[128];

				sprintf(subdevice, "%sp%d", device, i); 

				err = bio_publish_subdevice(device, subdevice, part[i].lba_start, part[i].lba_length);
				if (err < 0) {
					dprintf(INFO, "error publishing subdevice '%s'\n", subdevice);
					continue;
				}
				count++;
			}
		}
	} while(0);

	if (has_gpt) {
		/* Replace protective MBR entry with actual GPT entries. */
		partition_unpublish(device);
		err = partition_publish_gpt(dev, device);
		if (err >= 0)
			count = err;
	}

	bio_close(dev);

err:
	return (err < 0) ? err : count;
}

int partition_unpublish(const char *device)
{
	int i;
	int count;
	bdev_t *dev;
	char devname[512];	

	count = 0;
	for (i=0; i < 16; i++) {
		sprintf(devname, "%sp%d", device, i);

		dev = bio_open(devname);
		if (!dev)
			continue;

		bio_unregister_device(dev);
		bio_close(dev);
		count++;
	}

	return count;
}
