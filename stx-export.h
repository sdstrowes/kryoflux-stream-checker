#ifndef __STX_EXPORT_H__
#define __STX_EXPORT_H__

#include "disk-streams.h"
#include "fluxstream.h"

struct stx_stats {
	int tracks;          /* track blocks written */
	int sectors;         /* sector descriptors written */
	int timed;           /* sectors with non-standard timing */
	int crc_errors;      /* sectors with a data or ID CRC error */
	int fuzzy;           /* sectors with weak / fuzzy bits */
	int no_data;         /* IDs with no readable data field */
	int odd_ids;         /* IDs not matching the cylinder/side/1..10/512 norm */
	int ghost_tracks;    /* cylinders past 79 that only re-read another track */
};

/* Decode every track straight from its flux (independently of the main MFM
 * decoder: every ID is kept, whatever its values, and records straddling
 * the index are found) and write a Pasti .stx image (version 3, revision
 * 2) to path. Returns 0 on success. */
int export_stx(struct disk_streams *disk, const char *path, struct stx_stats *stats);

/* Fill sectors the main MFM decoder could not read (empty slots in
 * disk_data) with good-CRC reads from this decoder, before the filesystem
 * is read. Returns the number of sectors filled. */
int fill_missing_sectors(struct disk_streams *disk, struct disk *disk_data);

/* Recognise known copy protections from the flux (currently Rob Northen
 * Copylock ST's key sector) and print a "Copy protection: ..." line for
 * each. Returns the number found. */
int detect_protection(struct disk_streams *disk);

#endif
