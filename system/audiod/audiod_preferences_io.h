#pragma once
#include <stdint.h>
#include <stdio.h>
#include "abi/savanxp_abi.h"
#include "abi/savanxp_native_abi.h"
#include "audio/preferences.h"

/* The system calls are the includer's: sxn.h and audiod_print/audiod_error
 * from audiod_sys.h in audiod, a simulated volume in
 * tests/host/audio_preference_io_test.cpp. */

/* A separate mode of audiod writes a snapshot without holding up its mixer.
 * The child gets only an explicit stdin pipe, not the parent's PCM or ports. */
#define AUDIOD_PREFERENCE_SAVE_MAGIC 0x53505841u
/* The one person and their profile (docs/kernel/USERS_AND_PERMISSIONS.md).
 * The profile, its settings folder and every file written in it are made
 * theirs, 0600 or 0700, as init makes the profile at boot. */
#define AUDIOD_PROFILE_DIR "/users/user"
#define AUDIOD_SETTINGS_DIR "Settings"
#define AUDIOD_PROFILE_UID 1000u
#define AUDIOD_PROFILE_GID 1000u
struct audiod_preference_save {
    uint32_t magic, bytes, master_volume, master_muted;
    char text[SAVANXP_AUDIO_PREFERENCE_TEXT];
};
static int audiod_preference_path(const char* name, unsigned alternative, char* out, size_t capacity) {
    int count;
    if (alternative == 0) count = snprintf(out,capacity,"%s/%s/%s",AUDIOD_PROFILE_DIR,AUDIOD_SETTINGS_DIR,name);
    else if (alternative == 1) count = snprintf(out,capacity,"%s/%s/%s.previous",AUDIOD_PROFILE_DIR,AUDIOD_SETTINGS_DIR,name);
    else if (alternative == 2) count = snprintf(out,capacity,"%s/%s",AUDIOD_PROFILE_DIR,name);
    else count = snprintf(out,capacity,"/%s",name);
    return count < 0 || (size_t)count >= capacity ? -SAVANXP_E2BIG : 0;
}
static long audiod_preference_read_file(const char* name, char* text, size_t capacity) {
    unsigned alternative;
    for (alternative = 0; alternative < 4; ++alternative) {
        char path[256]; long fd, got = 0; size_t done = 0;
        int result = audiod_preference_path(name,alternative,path,sizeof(path));
        if (result < 0) return result;
        fd = sxn_open_file(path,SXN_FILE_READ);
        if (fd == -SAVANXP_ENOENT) continue;
        if (fd < 0) return fd;
        while (done < capacity) {
            got = sxn_read(fd,text+done,capacity-done);
            if (got <= 0) break;
            done += (size_t)got;
        }
        (void)sxn_close(fd);
        return got < 0 ? got : (long)done;
    }
    return -SAVANXP_ENOENT;
}
static long audiod_preference_transfer(long fd, void* data, size_t bytes, int writing) {
    size_t done = 0;
    while (done < bytes) {
        long result = writing ? sxn_write(fd,(const unsigned char*)data+done,bytes-done) :
                                sxn_read(fd,(unsigned char*)data+done,bytes-done);
        if (result <= 0) return result < 0 ? result : -SAVANXP_EIO;
        done += (size_t)result;
    }
    return 0;
}
/* Makes the directory (0700) and gives it to the person; one that is already
 * there is left as it is. */
static long audiod_preference_directory(const char* path) {
    long result = sxn_make_directory(path);
    if (result == -SAVANXP_EEXIST) return 0;
    if (result < 0) return result;
    return sxn_set_owner(path,AUDIOD_PROFILE_UID,AUDIOD_PROFILE_GID);
}
static long audiod_preference_write_file(const char* name, const void* data, size_t bytes) {
    char directory[256], path[256], temporary[288], previous[272];
    struct sxn_file_info old;
    struct sxn_native_info self;
    long result, fd;
    int count, moved = 0;
    /* /users itself ships in the image (diskfs/users, 0755). It is not made
     * here: SUN makes directories 0700, which would lock the person out. */
    result = audiod_preference_directory(AUDIOD_PROFILE_DIR);
    if (result < 0) return result;
    count = snprintf(directory,sizeof(directory),"%s/%s",AUDIOD_PROFILE_DIR,AUDIOD_SETTINGS_DIR);
    if (count < 0 || (size_t)count >= sizeof(directory)) return -SAVANXP_E2BIG;
    result = audiod_preference_directory(directory);
    if (result < 0) return result;
    result = audiod_preference_path(name,0,path,sizeof(path));
    if (result < 0) return result;
    result = sxn_info(&self);
    if (result < 0 || self.pid == 0) return -SAVANXP_EIO;
    count = snprintf(temporary,sizeof(temporary),"%s.%u.tmp",path,self.pid);
    if (count < 0 || (size_t)count >= sizeof(temporary)) return -SAVANXP_E2BIG;
    count = snprintf(previous,sizeof(previous),"%s.previous",path);
    if (count < 0 || (size_t)count >= sizeof(previous)) return -SAVANXP_E2BIG;
    /* Created 0600, or emptied keeping its owner and mode. */
    fd = sxn_create_file(temporary,SXN_CREATE_ALWAYS);
    if (fd < 0) return fd;
    result = audiod_preference_transfer(fd,(void*)data,bytes,1);
    (void)sxn_close(fd);
    if (!result) result = sxn_set_owner(temporary,AUDIOD_PROFILE_UID,AUDIOD_PROFILE_GID);
    /* Each rename syncs the whole volume before it returns, so the save is
     * two syncs per file, no more: the first makes the complete temporary
     * file and its owner durable before the canonical copy moves, the second
     * installs it. A rename replaces what is at its destination, so the old
     * previous copy goes with the first one. */
    if (!result) {
        result = sxn_query_path(path,&old);
        if (!result) {
            if (old.type != SXN_FILE_TYPE_FILE) result = -SAVANXP_EINVAL;
            else {
                result = sxn_rename_path(path,previous);
                /* A rename whose sync failed has still moved the file. */
                moved = sxn_query_path(path,&old) == -SAVANXP_ENOENT;
            }
        } else if (result == -SAVANXP_ENOENT) result = 0;
    }
    if (!result) result = sxn_rename_path(temporary,path);
    if (result < 0) {
        if (moved) (void)sxn_rename_path(previous,path);
        (void)sxn_delete_path(temporary);
    }
    return result;
}
static int audiod_preference_save_one(void) {
    static struct audiod_preference_save request;
    static struct savanxp_audio_preferences validated;
    char master[16];
    long got = sxn_read(0,&request,16);
    long result;
    int bytes;
    if (!got) return -1;
    if (got < 0) return (int)-got;
    result = got == 16 ? 0 : audiod_preference_transfer(0,(unsigned char*)&request+got,16-(size_t)got,0);
    if (result < 0) return (int)-result;
    if (request.magic != AUDIOD_PREFERENCE_SAVE_MAGIC || !request.bytes ||
        request.bytes > sizeof(request.text) || request.master_volume > 100 || request.master_muted > 1)
        return SAVANXP_EINVAL;
    result = audiod_preference_transfer(0,request.text,request.bytes,0);
    if (result < 0) return (int)-result;
    if (!savanxp_audio_preferences_decode(&validated,request.text,request.bytes)) return SAVANXP_EINVAL;
    bytes = snprintf(master,sizeof(master),"%u %u\n",request.master_volume,request.master_muted);
    result = audiod_preference_write_file("audio.cfg",master,(size_t)bytes);
    if (!result) result = audiod_preference_write_file("audio-mixer.cfg",request.text,request.bytes);
    if (result < 0) audiod_print("audiod: saving sound preferences failed (%s)\n",audiod_error(result));
    return result < 0 ? (int)-result : 0;
}
static int audiod_preference_save_child(void) {
    for (;;) {
        int32_t result = audiod_preference_save_one();
        if (result == -1) return 0;
        if (sxn_write(1,&result,sizeof(result)) != sizeof(result)) return SAVANXP_EPIPE;
    }
}
