/*
 * storage.h
 *
 *  Created on: 7 Jun 2026
 *      Author: gardn
 */

#ifndef MAIN_STORAGE_H_
#define MAIN_STORAGE_H_

#include "base.h"
#include "dirent.h"
#include <stddef.h>


void mount_sdcard(void);

//void restore_command_mode();

/*  Scan the output directory, and identify the index number for the first file encountered with a '.wav' extensions    */
/*  Return 1 when found, 0 when empty, or -1 when the directory cannot be scanned. Caller provides 256 bytes.           */
int get_next_dir_entry(char * filename);

/*  As get_next_dir_entry, but passes over the skip_count names in skip[]  */
#define BW_CLIP_NAME_MAX 64
#define BW_CLIP_NAME_LEN 22     /*  "Dxxxxxxyydddhhmmss.wav", and the "S...txt" status report;
                                    the server only accepts this length.
                                    Other .wav files are not clips and are left alone.  */
#define BW_FLAC_NAME_LEN 23     /*  "Dxxxxxxyydddhhmmss.flac" (1.7.0 on).  The server reads one more
                                    byte after a 22-byte name ending ".fla", then the file size  */

/*  True for a clip name the server takes: 22 bytes ending ".wav" or 23 ending ".flac"  */
bool is_clip_file_name(const char *name);
int get_next_dir_entry_excluding(char * filename, const char (*skip)[BW_CLIP_NAME_MAX], int skip_count);

/*  The clips waiting on the card to be uploaded, for the status report  */
typedef struct {
    uint32_t count;                         /*  Pending clips, WAV and FLAC  */
    uint32_t wav_count;                     /*  ...of which WAV (from before 1.7.0, or a failed encode)  */
    uint64_t bytes;                         /*  Their total size  */
    char     oldest[BW_CLIP_NAME_MAX];      /*  Earliest by the time in its name; "" if none  */
    char     newest[BW_CLIP_NAME_MAX];      /*  Latest  */
} bw_pending_summary_t;

/*  Scans the card's pending clips (as get_next_dir_entry finds them). 0, or -1 if the
 *  directory cannot be read.                                                          */
int summarise_pending_clips(bw_pending_summary_t *summary);

/*  Scan the output directory, and identify the index number for the first file encountered with a '.bin' extensions    */
/*  Return the index number for use by the caller                                                                       */
int archive_clip(char * filename);
int delete_clip(const char * filename);
int write_text_file(const char *filename, const char *text, size_t length);

void close_data_socket(void);

/*  Socket helpers shared by the clip upload and the firmware download  */
bool send_buffer(int fd, const void *data, size_t length);
bool receive_exact(int fd, void *data, size_t length);
bool connect_with_timeout(int fd, const struct sockaddr *address, socklen_t address_length);   /*  15 s  */
int save_recording(const char *filespec, const void *pcm_data, size_t pcm_length);
/*  Saves an encoded clip (1.7.0: FLAC) as <filespec><extension>, e.g. ".flac".  0 on success  */
int save_clip_bytes(const char *filespec, const char *extension, const void *data, size_t length);
int read_adc_voltage_gpio8(void);

/*  Lowest battery voltage seen while the modem is busy. A worn battery can read
 *  normally at rest and still sag far enough under modem load to cause brownouts.  */
void battery_load_reset(void);
void battery_load_sample(void);
int  battery_load_min_mv(void);     /*  0 if no sample has been taken  */
//void convert_wav16(const char * filespec);


/*  Renames pending clips named with the clock not set ("00" and the time since boot,
 *  1.9.1 on) to their real GMT time, boot_time + the time in the name, for those
 *  from_this_boot() accepts (an earlier boot's start is not known). Returns the
 *  number renamed, or -1 if the card could not be read.                            */
int restamp_unclocked_clips(time_t boot_time, bool (*from_this_boot)(uint32_t uptime_s));

/*  Reads up to length bytes of a file on the card from offset; bytes read, 0 at the end, -1 on error  */
int32_t read_file_chunk(const char *filespec, long offset, uint8_t *buffer, size_t length);
#define BW_UPLOAD_CHUNK 4096    /*  Bytes read from the card and handed to TCP at a time (txbuffer's size)  */

#endif /* MAIN_STORAGE_H_ */
