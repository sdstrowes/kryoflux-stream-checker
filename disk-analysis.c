#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include "atari-fs.h"
#include "disk-analysis-log.h"
#include "disk-streams.h"
#include "fluxstream.h"
#include "input.h"
#include "json-export.h"
#include "stx-export.h"
#include "mfm.h"
#include "visualise.h"

#include <sys/queue.h>

void print_help(char *binary_name)
{
	printf("%s:\n", binary_name);
	printf("Required:\n");
	printf(" -n <prefix>: common prefix for flux trace filenames\n");
	printf("Optional:\n");
	printf(" -d: enable debug\n");
	printf(" -h: this help\n");
	printf(" -o <dir>: extract files to directory\n");
	printf(" -v <file>: write flux visualisation to PNG file\n");
	printf(" -j <dir>: write flux/mfm/filesystem visualisation data to JSON in directory\n");
	printf(" -s <file>: write a raw sector image (.st) using the boot sector's geometry;\n"
	       "            unreadable sectors are written as zeros\n");
	printf(" -x <file>: write a Pasti image (.stx), keeping copy protection: odd sector\n"
	       "            IDs, CRC errors, fuzzy bits and sector timing\n");
}

/* Write every logical sector, in .st order, to path. Returns the number of
 * sectors that had to be zero-filled, or -1 on error. */
static int write_st_image(struct disk *disk_data, struct bpb *bpb, const char *path)
{
	FILE *f = fopen(path, "wb");
	if (f == NULL) {
		log_err("Cannot open %s: %s", path, strerror(errno));
		return -1;
	}
	uint8_t *zeros = calloc(bpb->bytes_per_sector, 1);
	int missing = 0;
	for (uint32_t lsn = 0; lsn < bpb->total_sectors; lsn++) {
		struct sector *s = get_logical_sector(disk_data, bpb, (uint16_t)lsn);
		const uint8_t *buf = zeros;
		if (s != NULL && s->data.data_len >= bpb->bytes_per_sector)
			buf = s->data.data;
		else
			missing++;
		if (fwrite(buf, 1, bpb->bytes_per_sector, f) != bpb->bytes_per_sector) {
			log_err("Write to %s failed: %s", path, strerror(errno));
			free(zeros);
			fclose(f);
			return -1;
		}
	}
	free(zeros);
	if (fclose(f) != 0) {
		log_err("Write to %s failed: %s", path, strerror(errno));
		return -1;
	}
	return missing;
}

void init_struct_disk(struct disk_streams *disk, char *name_prefix)
{
//	STAILQ_INIT(&disk->side[0]);
//	STAILQ_INIT(&disk->side[1]);

	int s, t;
	for (s = 0; s < SIDES; s++) {
		for (t = 0; t < TRACK_MAX; t++) {
			memset(&disk->side[s].t[t], 0, sizeof(struct track));
		}
	}
	//memset(&disk->side[0])

	disk->name_prefix = name_prefix;
}

void free_struct_disk(struct disk_streams *disk)
{
	int s, t;
	for (s = 0; s < SIDES; s++) {
		for (t = 0; t < TRACK_MAX; t++) {
			struct track *track = &disk->side[s].t[t];
			while (!LIST_EMPTY(&track->sectors)) {
				struct sector *sector = LIST_FIRST(&track->sectors);
				LIST_REMOVE(sector, next);
				free(sector->data.data);
				free(sector);
			}
			free(track->isb);
			track->isb = NULL;
			free_stream(track);
		}
	}
}

char *construct_filename(char *prefix, int side, int track)
{
	// this should be precisely the max, per the sprintf() format string
	int buffer_size = strlen(prefix) + 8 + 1;

	char *fn = (char *)malloc(buffer_size);
	if (fn == NULL) {
		log_err("malloc() failed; \"%s\"", strerror(errno));
		exit(1);
	}

	int rc = snprintf(fn, buffer_size, "%s%02u.%u.raw", prefix, track, side);
	if (rc >= buffer_size) {
		log_err("Filename truncated? \"%s\"", fn);
		log_err("Aborting");
		exit(1);
	}

	return fn;
}

int check_index_information(struct track *track, int side, int track_num)
{
	uint32_t i;
	for (i = 0; i + 1 < track->indices_idx; i++) {
		struct index *this_index = &track->index[i];
		struct index *next_index = &track->index[i+1];
		log_dbg("### i:%u, side:%u, track:%u: index: stream_pos:%u, sample_counter:%u, index_counter:%u",
			i, side, track_num,
			this_index->stream_pos,
			this_index->sample_counter,
			this_index->index_counter);

		log_dbg("### starting stream_pos:%x, ending_stream_pos:%x", this_index->stream_pos, next_index->stream_pos);
//		uint32_t s;
//		for (s = this_index->stream_pos; s < next_index->stream_pos; s++) {
//			printf("%02x %08x %04x %04x\n", i, s, track->isb[s], track->flux_buffer[s].val);
//		}

	}

	return 0;

}

//void parse_flux_values_from_isb(struct disk_streams *disk)
//{
//	int track;
//	int side;
//
//	for (side = 0; side < SIDES; side++) {
//		for (track = 0; track < TRACK_MAX; track++) {
//			int rc = parse_buffers_from_raw(&disk->side[side].t[track], side, track);
//			if (!rc) {
//				decode_flux(&disk->side[side].t[track]);
//				//STAILQ_INSERT_TAIL(&disk->side[side], track_data, next);
//			}
//			else {
//				log_dbg("Error parsing ISB from side:%u, track:%02d", side, track);
//				//free(track_data);
//			}
//		}
//	}
//}

void parse_buffers_from_files(struct disk_streams *disk)
{
	int track;
	int side;

	for (side = 0; side < SIDES; side++) {
		for (track = 0; track < TRACK_MAX; track++) {
			//struct track_data *track_data = malloc(sizeof(struct track_data));
			struct track *track_data = &disk->side[side].t[track];

			char *fn = construct_filename(disk->name_prefix, side, track);

			int rc = parse_buffers_from_raw(fn, track_data, side, track);
			if (!rc) {
				log_dbg("Loaded %s", fn);
				decode_flux(track_data);
				//STAILQ_INSERT_TAIL(&disk->side[side], track_data, next);
				check_index_information(track_data, side, track);
			}
			else {
				log_dbg("Error reading %s", fn);
			}

			free(fn);
		}
	}
}


void parse_atari_mfm_from_flux(struct disk_streams *disk, struct disk *disk_data)
{
	int s, t;
	for (s = 0; s < SIDES; s++) {
		for (t = 0; t < TRACK_MAX; t++) {
			decode_flux_to_mfm(disk_data, &disk->side[s].t[t]);
		}
	}
}

void consolidate_sectors(struct disk_streams *disk_streams, struct disk *disk_data)
{
	int s, t;
	for (s = 0; s < SIDES; s++) {
		for (t = 0; t < TRACK_MAX; t++) {
			struct track *track = &disk_streams->side[s].t[t];
			struct sector *sector;
			LIST_FOREACH(sector, &track->sectors, next) {
				if (sector->meta.calc_crc != sector->meta.disk_crc)
					continue;
				if (sector->data.calc_crc != sector->data.disk_crc)
					continue;

				int sec_idx = sector->meta.sector_num - 1;
				int trk_idx = sector->meta.track;
				int sid_idx = sector->meta.side;

				if (sid_idx < 0 || sid_idx >= SIDES)
					continue;
				if (trk_idx < 0 || trk_idx >= TRACK_MAX)
					continue;
				if (sec_idx < 0 || sec_idx >= MAX_SECTORS)
					continue;

				struct sector *dst = &disk_data->side[sid_idx].track[trk_idx].sector[sec_idx];
				if (dst->data.data != NULL)
					continue;

				dst->meta = sector->meta;
				dst->data = sector->data;
				sector->data.data = NULL;
			}
		}
	}
}

static int count_decoded_sectors(struct disk *disk_data)
{
	int count = 0;
	int s, t, sec;
	for (s = 0; s < 2; s++)
		for (t = 0; t < TRACK_MAX; t++)
			for (sec = 0; sec < MAX_SECTORS; sec++)
				if (disk_data->side[s].track[t].sector[sec].data.data != NULL)
					count++;
	return count;
}

int main(int argc, char *argv[])
{
	char c;
	char *fn_prefix  = NULL;
	char *out_dir    = NULL;
	char *vis_file   = NULL;
	char *json_dir   = NULL;
	char *st_file    = NULL;
	char *stx_file   = NULL;
	int log_level = LOG_INFO;

	opterr = 0;	// silence error output on bad options
	while ((c = getopt(argc, argv, "dhj:n:o:s:v:x:")) != -1) {
		switch (c) {
		case 'n': {
			fn_prefix = optarg;
			break;
		}
		case 'o': {
			out_dir = optarg;
			break;
		}
		case 'v': {
			vis_file = optarg;
			break;
		}
		case 'j': {
			json_dir = optarg;
			break;
		}
		case 's': {
			st_file = optarg;
			break;
		}
		case 'x': {
			stx_file = optarg;
			break;
		}
		case 'd': {
			log_level = LOG_DEBUG;
			break;
		}
		case 'h': {
			print_help(argv[0]);
			exit(0);
		}
		}
	}

	if (fn_prefix == NULL) {
		print_help(argv[0]);
		exit(1);
	}

	log_init("", log_level);

	struct disk disk_data;
	memset(&disk_data, 0, sizeof(disk_data));

	struct disk_streams disk;
	init_struct_disk(&disk, fn_prefix);

	parse_buffers_from_files(&disk);

	parse_atari_mfm_from_flux(&disk, &disk_data);

	if (vis_file != NULL) {
		if (generate_disk_image(&disk, vis_file) != 0)
			log_err("Failed to write visualisation to %s", vis_file);
		else
			printf("Visualisation written to: %s\n", vis_file);
	}

	consolidate_sectors(&disk, &disk_data);

	int recovered = fill_missing_sectors(&disk, &disk_data);
	if (recovered > 0)
		printf("Recovered %d sector%s the MFM decoder missed by re-decoding the flux\n",
		       recovered, recovered == 1 ? "" : "s");
	detect_protection(&disk);

	struct bpb bpb;
	struct bpb *bpb_ptr = NULL;
	struct fat fat;
	struct fat *fat_ptr = NULL;

	int have_bpb = (parse_boot_sector(&disk_data, &bpb) == 0);
	if (have_bpb) {
		bpb_ptr = &bpb;
		print_bpb(&bpb);
		check_sector_completeness(&disk_data, &bpb);

		if (read_fat(&disk_data, &bpb, &fat) == 0) {
			fat_ptr = &fat;
			print_fat_summary(&fat);
			print_directory_tree(&disk_data, &bpb, &fat);
		}
		else {
			log_err("Failed to read FAT");
		}
	}

	if (json_dir != NULL) {
		if (export_disk_json(&disk, &disk_data, bpb_ptr, fat_ptr, json_dir) != 0)
			log_err("Failed to write JSON export to %s", json_dir);
		else
			printf("JSON export written to: %s\n", json_dir);
	}

	if (stx_file != NULL) {
		struct stx_stats ss;
		if (export_stx(&disk, stx_file, &ss) == 0)
			printf("STX image written to: %s (%d tracks, %d sectors; %d timed, "
			       "%d CRC errors, %d fuzzy, %d without data, %d odd IDs, "
			       "%d ghost tracks dropped)\n",
			       stx_file, ss.tracks, ss.sectors, ss.timed, ss.crc_errors,
			       ss.fuzzy, ss.no_data, ss.odd_ids, ss.ghost_tracks);
	}

	if (st_file != NULL) {
		if (!have_bpb)
			log_err("No boot sector geometry; not writing %s", st_file);
		else {
			int missing = write_st_image(&disk_data, &bpb, st_file);
			if (missing >= 0)
				printf("Sector image written to: %s (%d of %u sectors zero-filled)\n",
				       st_file, missing, bpb.total_sectors);
		}
	}

	if (!have_bpb) {
		int decoded = count_decoded_sectors(&disk_data);
		if (decoded > 0)
			printf("Disk has %d readable MFM sectors but no valid boot sector.\n"
			       "This may be a copy-protected disk; no filesystem data to display.\n",
			       decoded);
		else
			printf("No readable sectors found on disk.\n");
		free_struct_disk(&disk);
		return 1;
	}

	if (fat_ptr == NULL) {
		free_struct_disk(&disk);
		return 1;
	}

	if (out_dir != NULL) {
		if (extract_files(&disk_data, &bpb, &fat, out_dir) == 0)
			printf("Extracted to: %s\n", out_dir);
	}

	free_fat(&fat);

	free_struct_disk(&disk);


	return 0;
}

