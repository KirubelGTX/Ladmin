// runner/FileBrowser.cc
// Implements directory listing, symlink create/resolve, and file
// permission (DAC) helpers for Ladmin's file manager. No SELinux, no XML
// context storage — just plain filesystem + DAC permission handling.

#include "FileBrowser.h"
#include <flutter_linux/flutter_linux.h>
#include <dirent.h>
#include <sys/stat.h>
#include <algorithm>
#include <cstdlib>
#include <pwd.h>
#include <grp.h>
#include <unistd.h>
#include <ftw.h>
#include <cstdio>
#include <cstring>

// get_real_home_directory — looks up PKEXEC_UID's home via getpwuid, falls back to getuid() if not set
std::string get_real_home_directory() {
  const char* pkexec_uid = getenv("PKEXEC_UID");
  uid_t uid = pkexec_uid ? static_cast<uid_t>(atoi(pkexec_uid)) : getuid();
  struct passwd* pw = getpwuid(uid);
  if (pw && pw->pw_dir) {
    return std::string(pw->pw_dir);
  }
  return "/root";
}

// get_file_permissions — stats path, decodes st_mode into 9 rwx booleans, looks up owner/group names via getpwuid/getgrgid
FilePermissions get_file_permissions(const std::string& path) {
  FilePermissions perms{};
  struct stat info;
  if (stat(path.c_str(), &info) != 0) return perms;

  struct passwd* pw = getpwuid(info.st_uid);
  struct group* gr = getgrgid(info.st_gid);
  perms.owner = pw ? pw->pw_name : std::to_string(info.st_uid);
  perms.group = gr ? gr->gr_name : std::to_string(info.st_gid);

  perms.owner_read = info.st_mode & S_IRUSR;
  perms.owner_write = info.st_mode & S_IWUSR;
  perms.owner_execute = info.st_mode & S_IXUSR;
  perms.group_read = info.st_mode & S_IRGRP;
  perms.group_write = info.st_mode & S_IWGRP;
  perms.group_execute = info.st_mode & S_IXGRP;
  perms.other_read = info.st_mode & S_IROTH;
  perms.other_write = info.st_mode & S_IWOTH;
  perms.other_execute = info.st_mode & S_IXOTH;
  return perms;
}

// list_all_users — walks /etc/passwd via getpwent, collects every username
std::vector<std::string> list_all_users() {
  std::vector<std::string> users;
  setpwent();
  struct passwd* pw;
  while ((pw = getpwent()) != nullptr) {
    users.push_back(pw->pw_name);
  }
  endpwent();
  return users;
}

// list_all_groups — walks /etc/group via getgrent, collects every group name
std::vector<std::string> list_all_groups() {
  std::vector<std::string> groups;
  setgrent();
  struct group* gr;
  while ((gr = getgrent()) != nullptr) {
    groups.push_back(gr->gr_name);
  }
  endgrent();
  return groups;
}

// _apply_permissions_to_one — converts a FilePermissions struct to mode bits and calls chmod/chown on a single path
static bool _apply_permissions_to_one(const std::string& path, const FilePermissions& perms) {
  mode_t mode = 0;
  if (perms.owner_read) mode |= S_IRUSR;
  if (perms.owner_write) mode |= S_IWUSR;
  if (perms.owner_execute) mode |= S_IXUSR;
  if (perms.group_read) mode |= S_IRGRP;
  if (perms.group_write) mode |= S_IWGRP;
  if (perms.group_execute) mode |= S_IXGRP;
  if (perms.other_read) mode |= S_IROTH;
  if (perms.other_write) mode |= S_IWOTH;
  if (perms.other_execute) mode |= S_IXOTH;

  if (chmod(path.c_str(), mode) != 0) return false;

  struct passwd* pw = getpwnam(perms.owner.c_str());
  struct group* gr = getgrnam(perms.group.c_str());
  if (pw && gr) {
    if (chown(path.c_str(), pw->pw_uid, gr->gr_gid) != 0) return false;
  }
  return true;
}

// _recursive_perms holds the target perms during an nftw() walk since nftw's callback can't take extra params
static FilePermissions _recursive_perms;

// _apply_permissions_cb — nftw() callback that applies _recursive_perms to each visited entry
static int _apply_permissions_cb(const char* path, const struct stat*, int, struct FTW*) {
  _apply_permissions_to_one(path, _recursive_perms);
  return 0;
}

// set_file_permissions — applies perms to path directly, or recursively via nftw() if recursive is true and path is a folder, calls _apply_permissions_to_one
bool set_file_permissions(const std::string& path, const FilePermissions& perms, bool recursive) {
  struct stat info;
  if (stat(path.c_str(), &info) != 0) return false;

  if (recursive && S_ISDIR(info.st_mode)) {
    _recursive_perms = perms;
    return nftw(path.c_str(), _apply_permissions_cb, 16, FTW_PHYS) == 0;
  }
  return _apply_permissions_to_one(path, perms);
}

// create_symlink — builds an auto-incrementing "_link" name in containing_folder, then calls symlink() to point it at target_path
bool create_symlink(const std::string& target_path, const std::string& containing_folder) {
  size_t slash_pos = target_path.find_last_of('/');
  std::string base_name = slash_pos == std::string::npos ? target_path : target_path.substr(slash_pos + 1);

  std::string candidate = containing_folder + "/" + base_name + "_link";
  int suffix = 2;
  struct stat info;
  while (stat(candidate.c_str(), &info) == 0) {
    candidate = containing_folder + "/" + base_name + "_link" + std::to_string(suffix);
    suffix++;
  }

  return symlink(target_path.c_str(), candidate.c_str()) == 0;
}

// resolve_symlink_target — checks if path is a symlink; if so, reads where it points and whether that target actually exists
SymlinkResolveResult resolve_symlink_target(const std::string& path) {
  SymlinkResolveResult result{false, false, ""};

  struct stat link_info;
  if (lstat(path.c_str(), &link_info) != 0) return result;
  if (!S_ISLNK(link_info.st_mode)) return result;

  result.is_symlink = true;

  char buffer[4096];
  ssize_t len = readlink(path.c_str(), buffer, sizeof(buffer) - 1);
  if (len < 0) {
    result.broken = true;
    return result;
  }
  buffer[len] = '\0';
  std::string target(buffer);

  if (target[0] != '/') {
    size_t slash_pos = path.find_last_of('/');
    std::string dir = slash_pos == std::string::npos ? "." : path.substr(0, slash_pos);
    target = dir + "/" + target;
  }

  struct stat target_info;
  if (stat(target.c_str(), &target_info) != 0) {
    result.broken = true;
    result.target_path = target;
    return result;
  }

  result.target_path = target;
  return result;
}

// list_directory — opens path with opendir/readdir, stats each entry to check folder vs file, skips names starting with '.' unless show_hidden is true, sorts result
std::vector<DirEntry> list_directory(const std::string& path, bool show_hidden, bool* path_exists) {
  std::vector<DirEntry> entries;
  struct stat check_info;
  if (stat(path.c_str(), &check_info) != 0 || !S_ISDIR(check_info.st_mode)) {
    if (path_exists) *path_exists = false;
    return entries;
  }
  if (path_exists) *path_exists = true;

  DIR* dir = opendir(path.c_str());
  if (!dir) return entries;

  struct dirent* entry;
  while ((entry = readdir(dir)) != nullptr) {
    std::string name = entry->d_name;
    if (name.empty() || name == "." || name == "..") continue;
    if (!show_hidden && name[0] == '.') continue;

    std::string full_path = path;
    if (full_path.back() != '/') full_path += '/';
    full_path += name;

    struct stat info;
    if (stat(full_path.c_str(), &info) != 0) continue;

    DirEntry item;
    item.name = name;
    item.is_folder = S_ISDIR(info.st_mode);
    entries.push_back(item);
  }
  closedir(dir);

  std::sort(entries.begin(), entries.end(), [](const DirEntry& a, const DirEntry& b) {
    if (a.is_folder != b.is_folder) return a.is_folder > b.is_folder;
    return a.name < b.name;
  });

  return entries;
}

// rename_path — renames/moves old_path to new_path, returns true on success
bool rename_path(const std::string& old_path, const std::string& new_path) {
  return rename(old_path.c_str(), new_path.c_str()) == 0;
}

// _delete_cb — nftw() callback that removes each visited entry (file or empty folder) during a recursive delete
static int _delete_cb(const char* path, const struct stat*, int typeflag, struct FTW*) {
  if (typeflag == FTW_DP) {
    return rmdir(path);
  }
  return unlink(path);
}

// delete_path — deletes path; recursively removes contents first if it's a folder, returns true on success
bool delete_path(const std::string& path) {
  struct stat info;
  if (stat(path.c_str(), &info) != 0) return false;

  if (S_ISDIR(info.st_mode)) {
    return nftw(path.c_str(), _delete_cb, 16, FTW_DEPTH | FTW_PHYS) == 0;
  }
  return unlink(path.c_str()) == 0;
}

// _fl_value_from_dir_entries — converts a list of DirEntry into an FlValue list of maps, each with "name" and "is_folder" keys
static FlValue* _fl_value_from_dir_entries(const std::vector<DirEntry>& entries) {
  FlValue* list = fl_value_new_list();
  for (const auto& entry : entries) {
    FlValue* map = fl_value_new_map();
    fl_value_set_string_take(map, "name", fl_value_new_string(entry.name.c_str()));
    fl_value_set_string_take(map, "is_folder", fl_value_new_bool(entry.is_folder));
    fl_value_append_take(list, map);
  }
  return list;
}

// _fl_value_from_permissions — converts a FilePermissions struct into an FlValue map with owner, group, and 9 rwx bool keys
static FlValue* _fl_value_from_permissions(const FilePermissions& perms) {
  FlValue* map = fl_value_new_map();
  fl_value_set_string_take(map, "owner", fl_value_new_string(perms.owner.c_str()));
  fl_value_set_string_take(map, "group", fl_value_new_string(perms.group.c_str()));
  fl_value_set_string_take(map, "owner_read", fl_value_new_bool(perms.owner_read));
  fl_value_set_string_take(map, "owner_write", fl_value_new_bool(perms.owner_write));
  fl_value_set_string_take(map, "owner_execute", fl_value_new_bool(perms.owner_execute));
  fl_value_set_string_take(map, "group_read", fl_value_new_bool(perms.group_read));
  fl_value_set_string_take(map, "group_write", fl_value_new_bool(perms.group_write));
  fl_value_set_string_take(map, "group_execute", fl_value_new_bool(perms.group_execute));
  fl_value_set_string_take(map, "other_read", fl_value_new_bool(perms.other_read));
  fl_value_set_string_take(map, "other_write", fl_value_new_bool(perms.other_write));
  fl_value_set_string_take(map, "other_execute", fl_value_new_bool(perms.other_execute));
  return map;
}

// _fl_value_from_strings — converts a list of std::string into a plain FlValue list of strings
static FlValue* _fl_value_from_strings(const std::vector<std::string>& items) {
  FlValue* list = fl_value_new_list();
  for (const auto& item : items) {
    fl_value_append_take(list, fl_value_new_string(item.c_str()));
  }
  return list;
}

// _get_string_arg — pulls a string value out of an FlValue map by key, returns empty string if missing/wrong type
static std::string _get_string_arg(FlValue* args, const char* key) {
  FlValue* v = fl_value_lookup_string(args, key);
  if (v == nullptr || fl_value_get_type(v) != FL_VALUE_TYPE_STRING) return "";
  return std::string(fl_value_get_string(v));
}

// _get_bool_arg — pulls a bool value out of an FlValue map by key, returns false if missing/wrong type
static bool _get_bool_arg(FlValue* args, const char* key) {
  FlValue* v = fl_value_lookup_string(args, key);
  if (v == nullptr || fl_value_get_type(v) != FL_VALUE_TYPE_BOOL) return false;
  return fl_value_get_bool(v);
}

// _file_browser_method_call_cb — dispatches every incoming method call from Dart to the matching FileBrowser.cc function, based on method name
static void _file_browser_method_call_cb(FlMethodChannel* channel, FlMethodCall* method_call, gpointer user_data) {
  const gchar* method = fl_method_call_get_name(method_call);
  FlValue* args = fl_method_call_get_args(method_call);
  g_autoptr(FlMethodResponse) response = nullptr;

  if (strcmp(method, "listDirectory") == 0) {
    std::string path = _get_string_arg(args, "path");
    bool show_hidden = _get_bool_arg(args, "show_hidden");
    std::vector<DirEntry> entries = list_directory(path, show_hidden);
    response = FL_METHOD_RESPONSE(fl_method_success_response_new(_fl_value_from_dir_entries(entries)));

  } else if (strcmp(method, "getHomeDirectory") == 0) {
    std::string home = get_real_home_directory();
    response = FL_METHOD_RESPONSE(fl_method_success_response_new(fl_value_new_string(home.c_str())));

  } else if (strcmp(method, "getFilePermissions") == 0) {
    std::string path = _get_string_arg(args, "path");
    FilePermissions perms = get_file_permissions(path);
    response = FL_METHOD_RESPONSE(fl_method_success_response_new(_fl_value_from_permissions(perms)));

  } else if (strcmp(method, "listUsers") == 0) {
    response = FL_METHOD_RESPONSE(fl_method_success_response_new(_fl_value_from_strings(list_all_users())));

  } else if (strcmp(method, "listGroups") == 0) {
    response = FL_METHOD_RESPONSE(fl_method_success_response_new(_fl_value_from_strings(list_all_groups())));

  } else if (strcmp(method, "setFilePermissions") == 0) {
    std::string path = _get_string_arg(args, "path");
    FilePermissions perms;
    perms.owner = _get_string_arg(args, "owner");
    perms.group = _get_string_arg(args, "group");
    perms.owner_read = _get_bool_arg(args, "owner_read");
    perms.owner_write = _get_bool_arg(args, "owner_write");
    perms.owner_execute = _get_bool_arg(args, "owner_execute");
    perms.group_read = _get_bool_arg(args, "group_read");
    perms.group_write = _get_bool_arg(args, "group_write");
    perms.group_execute = _get_bool_arg(args, "group_execute");
    perms.other_read = _get_bool_arg(args, "other_read");
    perms.other_write = _get_bool_arg(args, "other_write");
    perms.other_execute = _get_bool_arg(args, "other_execute");
    bool recursive = _get_bool_arg(args, "recursive");
    bool ok = set_file_permissions(path, perms, recursive);
    response = FL_METHOD_RESPONSE(fl_method_success_response_new(fl_value_new_bool(ok)));

  } else if (strcmp(method, "renamePath") == 0) {
    std::string old_path = _get_string_arg(args, "old_path");
    std::string new_path = _get_string_arg(args, "new_path");
    bool ok = rename_path(old_path, new_path);
    response = FL_METHOD_RESPONSE(fl_method_success_response_new(fl_value_new_bool(ok)));

  } else if (strcmp(method, "deletePath") == 0) {
    std::string path = _get_string_arg(args, "path");
    bool ok = delete_path(path);
    response = FL_METHOD_RESPONSE(fl_method_success_response_new(fl_value_new_bool(ok)));

  } else if (strcmp(method, "createSymlinkAt") == 0) {
    std::string target_path = _get_string_arg(args, "target_path");
    std::string containing_folder = _get_string_arg(args, "containing_folder");
    bool ok = create_symlink(target_path, containing_folder);
    response = FL_METHOD_RESPONSE(fl_method_success_response_new(fl_value_new_bool(ok)));

  } else {
    response = FL_METHOD_RESPONSE(fl_method_not_implemented_response_new());
  }

  fl_method_call_respond(method_call, response, nullptr);
}

// forward declaration from layer2_engine.cc 🔗
extern "C" bool send_packet(const char* message);
// forward declaration from logs.cc 🔗
extern "C" void push_log(const char* entry);
// forward declaration from DaemonSocketManager.cc 🔗
extern "C" void daemon_socket_send_command(const char* msg);
extern "C" bool daemon_socket_wait_for_enter_path(int timeout_ms);
// forward declarations from logs.cc 🔗
extern "C" void register_log_listener(void(*cb)(const std::string&));
extern "C" void unregister_log_listener(void(*cb)(const std::string&));

// g_sncaZipDest — holds the destination folder for the currently pending SNCA extract, read by the static listener callback 📦
static std::string g_sncaZipDest;

// _snca_filetransuc_cb — fires on every log line; when it sees FILETRANSUC, extracts compact.zip into g_sncaZipDest and deletes it
static void _snca_filetransuc_cb(const std::string& line) {
    if (line.find("FILETRANSUC") == std::string::npos) return;
    unregister_log_listener(_snca_filetransuc_cb);
    std::string zipPath = g_sncaZipDest + "/compact.zip";
    std::string cmd = "unzip -o \"" + zipPath + "\" -d \"" + g_sncaZipDest + "\" && rm -f \"" + zipPath + "\"";
    system(cmd.c_str());
    push_log(("✅ SNCA extracted + compact.zip deleted → " + g_sncaZipDest).c_str());
}

// g_rccaZipPath — holds the PC-side compact.zip path to delete after RCCA transfer completes 📦
static std::string g_rccaZipPath;

// _rcca_filetransuc_cb — fires on every log line; when it sees FILETRANSUC, deletes compact.zip on PC side and unregisters itself 🗑️
static void _rcca_filetransuc_cb(const std::string& line) {
    if (line.find("FILETRANSUC") == std::string::npos) return;
    unregister_log_listener(_rcca_filetransuc_cb);
    if (remove(g_rccaZipPath.c_str()) == 0) {
        push_log(("🗑️ RCCA compact.zip deleted → " + g_rccaZipPath).c_str());
    } else {
        push_log(("❌ RCCA failed to delete compact.zip → " + g_rccaZipPath).c_str());
    }
}

// fl_handle_fr — strips [ ] from payload, lists that path, builds Android-style [name.type,...] listing, sends FL:FA or FL:FAA back via send_packet depending on who asked
void fl_handle_fr(const std::string& sender, const std::string& payload, bool fromAndroidRequest) {
    // strip [ ] brackets from path
    std::string path = payload;
    if (!path.empty() && path.front() == '[') path = path.substr(1);
    if (!path.empty() && path.back() == ']') path = path.substr(0, path.size() - 1);

    // list the directory using existing list_directory()
    bool exists = false;
    std::vector<DirEntry> entries = list_directory(path, true, &exists);

    // build Android-style [name.folder,name.file,...] string
    std::string listing = "[";
    for (size_t i = 0; i < entries.size(); i++) {
        if (i > 0) listing += ",";
        listing += entries[i].name + "." + (entries[i].is_folder ? "folder" : "file");
    }
    listing += "]";

    // send FL:FA (phone asked) or FL:FAA (android asked) back, depending on who requested 📂
    std::string replySignal = fromAndroidRequest ? "FL:FAA" : "FL:FA";
    std::string reply = replySignal + "|LA:" + sender + "|" + listing;
    send_packet(reply.c_str());
    push_log(("📂 FL:FR/FRA handled → " + reply).c_str());
}

// fl_handle_sn — PC receives FL:SN from phone: phone wants to send one file to PC.
// parse [phoneSrc]:[pcDst], reply accepted, send FILE_D to daemon, send paths.
void fl_handle_sn(const std::string& sender, const std::string& payload) {
    // payload format: [phoneSrc]:[pcDst] — split at ]:[ boundary directly
    const std::string sep = "]:[";
    size_t split = payload.find(sep);
    if (split == std::string::npos) { push_log(("❌ FL:SN bad payload: " + payload).c_str()); return; }
    // strip leading [ from phoneSrc and trailing ] from pcDst
    std::string phoneSrc = payload.substr(1, split - 1);
    std::string pcDst    = payload.substr(split + sep.size());
    if (!pcDst.empty() && pcDst.back() == ']') pcDst = pcDst.substr(0, pcDst.size() - 1);

    // reply accepted to phone 📡
    std::string reply = "FL:SNA|LA:" + sender + "|accepted";
    send_packet(reply.c_str());
    push_log(("📥 FL:SNA accepted → phoneSrc=" + phoneSrc + " pcDst=" + pcDst).c_str());

    // wait 500ms for phone daemon to get ready ⏳
    usleep(500000);

    // send FILE_D to our daemon command socket 🔌
    daemon_socket_send_command("FILE_D");

    // wait for daemon to say "enter path" 📋
    usleep(300000);

    // send [phoneSrc]:[pcDst] to daemon command socket 📤
    std::string pathCmd = "[" + phoneSrc + "]:[" + pcDst + "]";
    daemon_socket_send_command(pathCmd.c_str());
}

// fl_handle_sna — PC receives FL:SNA from phone (phone-initiated send): phone wants to send
// one file to PC. checks parent folder of pcDst exists first, replies accepted/rejected,
// then same FILE_D + path-send flow as fl_handle_sn.
void fl_handle_sna(const std::string& sender, const std::string& payload) {
    // payload format: [phoneSrc]:[pcDst] — split at ]:[ boundary directly
    const std::string sep = "]:[";
    size_t split = payload.find(sep);
    if (split == std::string::npos) { push_log(("❌ FL:SNA bad payload: " + payload).c_str()); return; }
    // strip leading [ from phoneSrc and trailing ] from pcDst
    std::string phoneSrc = payload.substr(1, split - 1);
    std::string pcDst    = payload.substr(split + sep.size());
    if (!pcDst.empty() && pcDst.back() == ']') pcDst = pcDst.substr(0, pcDst.size() - 1);

    // check parent folder of pcDst exists 🔍
    size_t slash = pcDst.find_last_of('/');
    std::string parentDir = slash == std::string::npos ? "/" : pcDst.substr(0, slash);
    struct stat info;
    if (stat(parentDir.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) {
        std::string reject = "FL:SNA|LA:" + sender + "|rejected";
        send_packet(reject.c_str());
        push_log(("❌ FL:SNA rejected — parent folder missing → " + parentDir).c_str());
        return;
    }

    // reply accepted to phone 📡
    std::string reply = "FL:SNA|LA:" + sender + "|accepted";
    send_packet(reply.c_str());
    push_log(("📥 FL:SNA accepted → phoneSrc=" + phoneSrc + " pcDst=" + pcDst).c_str());

    // wait 500ms for phone daemon to get ready ⏳
    usleep(500000);

    // send FILE_D to our daemon command socket 🔌
    daemon_socket_send_command("FILE_D");
}

// fl_handle_snca — PC receives FL:SNCA from phone: phone wants to send multiple items (zipped) to PC.
// parse [count:path1:...:pcDst], check pcDst's parent exists, reply accepted/rejected,
// send FILE_D, register a FILETRANSUC listener to extract+delete compact.zip once transfer finishes.
void fl_handle_snca(const std::string& sender, const std::string& payload) {
    // strip outer [ ]
    std::string inner = payload;
    if (!inner.empty() && inner.front() == '[') inner = inner.substr(1);
    if (!inner.empty() && inner.back() == ']') inner = inner.substr(0, inner.size() - 1);

    // split all tokens by ':' — first is count, last is pcDst
    std::vector<std::string> tokens;
    std::string s = inner;
    size_t pos;
    while ((pos = s.find(':')) != std::string::npos) {
        tokens.push_back(s.substr(0, pos));
        s = s.substr(pos + 1);
    }
    tokens.push_back(s);
    if (tokens.size() < 2) { push_log(("❌ FL:SNCA bad payload: " + inner).c_str()); return; }
    std::string pcDst = tokens.back();

    // check parent folder of pcDst exists 🔍
    size_t slash = pcDst.find_last_of('/');
    std::string parentDir = slash == std::string::npos ? "/" : pcDst.substr(0, slash);
    struct stat info;
    if (stat(parentDir.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)) {
        std::string reject = "FL:SNCA|LA:" + sender + "|rejected";
        send_packet(reject.c_str());
        push_log(("❌ FL:SNCA rejected — parent folder missing → " + parentDir).c_str());
        return;
    }

    // reply accepted to phone 📡
    std::string reply = "FL:SNCA|LA:" + sender + "|accepted";
    send_packet(reply.c_str());
    push_log(("📥 FL:SNCA accepted → payload=" + inner).c_str());

    // wait 500ms for phone to get ready ⏳
    usleep(500000);

    // send FILE_D to our daemon command socket 🔌
    daemon_socket_send_command("FILE_D");

    // register listener BEFORE the file lands, so we don't miss FILETRANSUC 🔔
    g_sncaZipDest = parentDir;
    register_log_listener(_snca_filetransuc_cb);

    // wait for daemon to say "enter path" 📋
    usleep(300000);

    // send [compact.zip phone path]:[pcDst/compact.zip] to daemon 📤
    std::string pathCmd = "[/data/admin/.temp/compact.zip]:[" + pcDst + "/compact.zip]";
    daemon_socket_send_command(pathCmd.c_str());
}

// fl_handle_snc — PC receives FL:SNC from phone: phone wants to send multiple files (zipped) to PC.
// parse [count:path1:...:pcDst], reply accepted, send FILE_D, send compact.zip paths.
void fl_handle_snc(const std::string& sender, const std::string& payload) {
    // strip outer [ ]
    std::string inner = payload;
    if (!inner.empty() && inner.front() == '[') inner = inner.substr(1);
    if (!inner.empty() && inner.back() == ']') inner = inner.substr(0, inner.size() - 1);

    // reply accepted to phone 📡
    std::string reply = "FL:SNCA|LA:" + sender + "|accepted";
    send_packet(reply.c_str());
    push_log(("📥 FL:SNCA accepted → payload=" + inner).c_str());

    // wait 500ms for phone to get ready ⏳
    usleep(500000);

    // send FILE_D to our daemon command socket 🔌
    daemon_socket_send_command("FILE_D");

    // wait for daemon to say "enter path" 📋
    usleep(300000);

    // last colon-separated token is pcDst, rest are phone paths
    std::vector<std::string> tokens;
    std::string s = inner;
    size_t pos;
    while ((pos = s.find(':')) != std::string::npos) {
        tokens.push_back(s.substr(0, pos));
        s = s.substr(pos + 1);
    }
    tokens.push_back(s);

    // first token is count, last is pcDst
    std::string pcDst = tokens.back();
    // compact.zip will land at pcDst/compact.zip
    std::string pcZipPath = pcDst + "/compact.zip";

    // send [compact.zip phone path]:[pcDst] to daemon 📤
    // phone side already zipped into /data/admin/.temp/compact.zip
    std::string pathCmd = "[/data/admin/.temp/compact.zip]:[" + pcZipPath + "]";
    daemon_socket_send_command(pathCmd.c_str());
}

// fl_handle_rc — PC receives FL:RC from phone: phone wants to pull one PC file.
// parse [pcSrc]:[phoneDst], check file exists, reply accepted, send FILE_U, send paths.
void fl_handle_rc(const std::string& sender, const std::string& payload) {
    // payload format: [pcSrc]:[phoneDst] — split at ]:[ boundary directly
    const std::string sep = "]:[";
    size_t split = payload.find(sep);
    if (split == std::string::npos) { push_log(("❌ FL:RC bad payload: " + payload).c_str()); return; }
    // strip leading [ from pcSrc and trailing ] from phoneDst
    std::string pcSrc    = payload.substr(1, split - 1);
    std::string phoneDst = payload.substr(split + sep.size());
    if (!phoneDst.empty() && phoneDst.back() == ']') phoneDst = phoneDst.substr(0, phoneDst.size() - 1);

    // check file exists 🔍
    struct stat info;
    if (stat(pcSrc.c_str(), &info) != 0) {
        std::string reject = "FL:RCA|LA:" + sender + "|rejected";
        send_packet(reject.c_str());
        push_log(("❌ FL:RCA file not found → " + pcSrc).c_str());
        return;
    }

    // reply accepted to phone 📡
    std::string reply = "FL:RCA|LA:" + sender + "|accepted";
    send_packet(reply.c_str());
    push_log(("📤 FL:RCA accepted → pcSrc=" + pcSrc + " phoneDst=" + phoneDst).c_str());

    // wait 500ms for phone daemon to get ready ⏳
    usleep(500000);

    // send FILE_U to our daemon command socket 🔌
    daemon_socket_send_command("FILE_U");

    // wait for daemon to say "enter path" 📋
    if (!daemon_socket_wait_for_enter_path(5000)) {
        push_log("❌ FL:RCA — daemon never asked for path");
        return;
    }

    // send [pcSrc]:[phoneDst] to daemon command socket 📤
    std::string pathCmd = "[" + pcSrc + "]:[" + phoneDst + "]";
    daemon_socket_send_command(pathCmd.c_str());
}

// fl_handle_rcc — PC receives FL:RCC from phone: phone wants to pull multiple PC files (zipped).
// parse [count:path1:...:phoneDst], zip all paths into compact.zip, reply accepted, send FILE_U, send paths.
void fl_handle_rcc(const std::string& sender, const std::string& payload) {
    // strip outer [ ]
    std::string inner = payload;
    if (!inner.empty() && inner.front() == '[') inner = inner.substr(1);
    if (!inner.empty() && inner.back() == ']') inner = inner.substr(0, inner.size() - 1);

    // split all tokens by ':'
    std::vector<std::string> tokens;
    std::string s = inner;
    size_t pos;
    while ((pos = s.find(':')) != std::string::npos) {
        tokens.push_back(s.substr(0, pos));
        s = s.substr(pos + 1);
    }
    tokens.push_back(s);

    // first token is count, last is phoneDst, middle are pc paths
    if (tokens.size() < 3) { push_log("❌ FL:RCC bad payload"); return; }
    std::string phoneDst = tokens.back();
    std::vector<std::string> pcPaths(tokens.begin() + 1, tokens.end() - 1);

    // filter only existing paths 🔍
    std::vector<std::string> validPaths;
    for (const auto& p : pcPaths) {
        struct stat info;
        if (stat(p.c_str(), &info) == 0) validPaths.push_back(p);
    }
    if (validPaths.empty()) {
        std::string reject = "FL:RCCA|LA:" + sender + "|rejected";
        send_packet(reject.c_str());
        push_log("❌ FL:RCCA no valid paths found");
        return;
    }

    // create temp dir if needed 📁
    system("mkdir -p /data/admin/.temp");
    system("rm -f /data/admin/.temp/compact.zip");

    // zip all valid paths into compact.zip 📦
    for (const auto& p : validPaths) {
        size_t slash = p.find_last_of('/');
        std::string parent = slash == std::string::npos ? "." : p.substr(0, slash);
        std::string name   = slash == std::string::npos ? p   : p.substr(slash + 1);
        std::string cmd = "cd \"" + parent + "\" && zip -0 -r -g /data/admin/.temp/compact.zip \"" + name + "\"";
        system(cmd.c_str());
    }

    // reply accepted to phone 📡
    std::string reply = "FL:RCCA|LA:" + sender + "|accepted";
    send_packet(reply.c_str());
    push_log(("📤 FL:RCCA accepted → zipped " + std::to_string(validPaths.size()) + " items → phoneDst=" + phoneDst).c_str());

    // wait 500ms for phone daemon to get ready ⏳
    usleep(500000);

    // send FILE_U to our daemon command socket 🔌
    daemon_socket_send_command("FILE_U");

    // wait for daemon to say "enter path" 📋
    usleep(300000);

    // register listener to delete compact.zip on PC after transfer done 🗑️
    g_rccaZipPath = "/data/admin/.temp/compact.zip";
    register_log_listener(_rcca_filetransuc_cb);

    // send [compact.zip]:[phoneDst] to daemon — phoneDst already ends in /compact.zip 📤
    std::string pcZip = "/data/admin/.temp/compact.zip";
    std::string pathCmd = "[" + pcZip + "]:[" + phoneDst + "]";
    daemon_socket_send_command(pathCmd.c_str());
}

// register_file_browser_channel — creates the "com.ladmin/filebrowser" method channel and wires up its handler to all the functions in this file
void register_file_browser_channel(FlBinaryMessenger* messenger) {
  g_autoptr(FlStandardMethodCodec) codec = fl_standard_method_codec_new();
  FlMethodChannel* channel = fl_method_channel_new(
      messenger, "com.ladmin/filebrowser", FL_METHOD_CODEC(codec));
  fl_method_channel_set_method_call_handler(
      channel, _file_browser_method_call_cb, nullptr, nullptr);
}