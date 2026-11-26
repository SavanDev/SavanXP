#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include "abi/savanxp_abi.h"
#include "abi/savanxp_native_abi.h"

// Exercise audiod's actual save worker (system/audiod/audiod_preferences_io.h)
// against a simulated volume with SUN's file calls: a rename replaces what is
// at its destination and syncs the volume before it returns, so a failed sync
// still leaves the file moved. Failures are injected at the durability and
// installation edges.
namespace {
struct Node { std::string data; unsigned type = SXN_FILE_TYPE_FILE, mode = 0600, uid = 0, gid = 0; };
struct Handle { std::string path; size_t offset = 0; };
std::map<std::string,Node> files;
std::map<long,Handle> handles;
std::string input, output;
size_t input_offset;
long next_fd = 10;
int writes_before_failure = -1, syncs_before_failure = -1;
bool fail_install, fail_rotate;
unsigned sync_count;
constexpr const char* profile = "/users/user";
constexpr const char* settings = "/users/user/Settings";
constexpr const char* canonical = "/users/user/Settings/audio.cfg";
constexpr const char* previous = "/users/user/Settings/audio.cfg.previous";
void check(bool ok, const char* message) {
    if (!ok) { std::fprintf(stderr,"FAIL: %s\n",message); std::exit(1); }
}
long sxn_open_file(const char* path, unsigned) {
    if (!files.count(path)) return -SAVANXP_ENOENT;
    handles[next_fd] = {path,0}; return next_fd++;
}
long sxn_create_file(const char* path, unsigned) {
    // Created 0600 and the creator's, or emptied keeping its owner and mode.
    if (files.count(path)) files[path].data.clear();
    else files[path] = {"",SXN_FILE_TYPE_FILE,0600,0,0};
    handles[next_fd] = {path,0}; return next_fd++;
}
long sxn_close(long fd) { handles.erase(fd); return 0; }
long sxn_read(long fd, void* data, unsigned long count) {
    auto& text = fd == 0 ? input : files.at(handles.at(fd).path).data;
    auto& offset = fd == 0 ? input_offset : handles.at(fd).offset;
    // Deliberately fragment reads to test request/file assembly.
    count = std::min({size_t(count),text.size()-offset,size_t(7)});
    std::memcpy(data,text.data()+offset,count); offset += count; return long(count);
}
long sxn_write(long fd, const void* data, unsigned long count) {
    if (!writes_before_failure--) return -SAVANXP_ENOSPC;
    auto& text = fd == 1 ? output : files.at(handles.at(fd).path).data;
    text.append(static_cast<const char*>(data),count); return long(count);
}
long sxn_query_path(const char* path, struct sxn_file_info* info) {
    if (!files.count(path)) return -SAVANXP_ENOENT;
    const Node& node = files.at(path);
    *info = {}; info->type = node.type; info->mode = node.mode; info->uid = node.uid; info->gid = node.gid;
    info->size = node.data.size();
    return 0;
}
long sxn_make_directory(const char* path) {
    if (files.count(path)) return -SAVANXP_EEXIST;
    files[path] = {"",SXN_FILE_TYPE_DIRECTORY,0700,0,0}; return 0;
}
long sxn_set_owner(const char* path, uint32_t uid, uint32_t gid) {
    if (!files.count(path)) return -SAVANXP_ENOENT;
    files.at(path).uid = uid; files.at(path).gid = gid; return 0;
}
long sxn_info(struct sxn_native_info* info) { *info = {}; info->pid = 42; return 0; }
long sxn_delete_path(const char* path) { return files.erase(path) ? 0 : -SAVANXP_ENOENT; }
long sxn_rename_path(const char* old_path, const char* new_path) {
    if (!files.count(old_path)) return -SAVANXP_ENOENT;
    if ((fail_install && std::strstr(old_path,".tmp")) || (fail_rotate && !std::strcmp(old_path,canonical)))
        return -SAVANXP_EIO;
    files[new_path] = files.at(old_path); files.erase(old_path);
    ++sync_count;
    return !syncs_before_failure-- ? -SAVANXP_EIO : 0;
}
void audiod_print(const char*, ...) {}
const char* audiod_error(long) { return "injected error"; }
}
#include "../../system/audiod/audiod_preferences_io.h"

static void reset() {
    files.clear(); handles.clear(); input.clear(); output.clear(); input_offset = 0;
    writes_before_failure = syncs_before_failure = -1; fail_install = fail_rotate = false; sync_count = 0;
    files[profile] = {"",SXN_FILE_TYPE_DIRECTORY,0700,1000,1000};
    files[settings] = {"",SXN_FILE_TYPE_DIRECTORY,0700,1000,1000};
    files[canonical] = {"old\n",SXN_FILE_TYPE_FILE,0600,1000,1000};
    files[previous] = {"older\n",SXN_FILE_TYPE_FILE,0600,1000,1000};
}
static std::string request() {
    savanxp_audio_preferences preferences;
    savanxp_audio_preferences_init(&preferences);
    audiod_preference_save save = {};
    save.magic = AUDIOD_PREFERENCE_SAVE_MAGIC; save.master_volume = 62; save.master_muted = 1;
    save.bytes = unsigned(savanxp_audio_preferences_encode(&preferences,save.text,sizeof(save.text)));
    return {reinterpret_cast<const char*>(&save),16+save.bytes};
}
int main() {
    reset();
    check(!audiod_preference_write_file("audio.cfg","new\n",4),"replace a complete existing file");
    check(files.at(canonical).data == "new\n" && files.at(previous).data == "old\n","keep last complete canonical as previous");
    check(files.at(canonical).mode == 0600 && files.at(canonical).uid == 1000 &&
          files.at(canonical).gid == 1000,"private file belongs to the profile user");
    check(sync_count == 2,"one file is two syncs: rotation, then installation");
    for (unsigned failure = 0; failure < 4; ++failure) {
        reset();
        if (failure == 0) writes_before_failure = 0;
        if (failure == 1) syncs_before_failure = 0;
        if (failure == 2) fail_rotate = true;
        if (failure == 3) fail_install = true;
        check(audiod_preference_write_file("audio.cfg","new\n",4) < 0,"report failed write/sync/rotation/install");
        check(files.at(canonical).data == "old\n","failure preserves/restores old canonical");
        check(!files.count(std::string(canonical)+".42.tmp"),"failed snapshot leaves no temporary file");
    }
    reset(); files.erase(canonical); files.erase(previous); files.erase(settings); files.erase(profile);
    check(!audiod_preference_write_file("audio.cfg","new\n",4),"a missing profile and settings folder are made");
    check(files.at(profile).type == SXN_FILE_TYPE_DIRECTORY && files.at(profile).uid == 1000 &&
          files.at(settings).type == SXN_FILE_TYPE_DIRECTORY && files.at(settings).uid == 1000 &&
          files.at(settings).gid == 1000,"the folders made belong to the profile user");
    check(files.at(canonical).data == "new\n" && files.at(canonical).uid == 1000 && !files.count(previous),
          "the first save has no previous copy to keep");
    reset(); files.erase(canonical);
    char text[64] = {};
    check(audiod_preference_read_file("audio.cfg",text,sizeof(text)) == 6 && !std::memcmp(text,"older\n",6),
          "missing canonical recovers previous before legacy locations");
    reset(); files[canonical].data = "broken";
    check(audiod_preference_read_file("audio.cfg",text,sizeof(text)) == 6 && !std::memcmp(text,"broken",6),
          "malformed canonical is surfaced to strict parser, never silently replaced by older state");
    reset(); input = request();
    check(!audiod_preference_save_child() && output.size() == sizeof(int32_t),"worker returns one explicit result and exits at EOF");
    int32_t status = -1; std::memcpy(&status,output.data(),sizeof(status));
    // audio.cfg is rotated and installed; audio-mixer.cfg has no copy yet to
    // rotate, so it is only installed: three syncs, the last one the final.
    check(status == 0 && sync_count == 3 && files.at(canonical).data == "62 1\n",
          "successful worker acknowledges after all three durability points");
    reset(); input = request(); syncs_before_failure = 2;
    check(!audiod_preference_save_child(),"worker survives failed final sync until parent closes pipe");
    std::memcpy(&status,output.data(),sizeof(status));
    check(status == SAVANXP_EIO,"failed final sync never acknowledges durability");
    reset(); input = request(); input.back() = '?';
    check(audiod_preference_save_one() == SAVANXP_EINVAL && files.at(canonical).data == "old\n", "malformed request cannot write preferences");
    reset(); input = request().substr(0,20);
    check(audiod_preference_save_one() == SAVANXP_EIO && files.at(canonical).data == "old\n", "truncated request cannot write preferences");
    reset(); input = request()+request();
    check(!audiod_preference_save_child() && output.size() == 2*sizeof(int32_t),"persistent worker accepts consecutive complete snapshots");
    std::puts("audio-preference-io-test: PASS (replacement, ownership, missing profile, rollback, durability, malformed requests and persistent worker)");
}
