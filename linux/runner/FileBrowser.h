// runner/FileBrowser.h
// Declares directory listing, symlink create/resolve, and file permission
// (DAC) helpers for Ladmin's file manager. Used by my_application.cc's
// method channel handlers (com.ladmin/filebrowser).

#ifndef FILE_BROWSER_H_
#define FILE_BROWSER_H_

#include <string>
#include <vector>

typedef struct _FlBinaryMessenger FlBinaryMessenger;

// DirEntry — one item in a directory listing: its name and whether it's a folder
struct DirEntry {
  std::string name;
  bool is_folder;
};

// list_directory — reads the given path, returns its entries sorted (folders first, then alphabetical); skips hidden (dot) files unless show_hidden is true
std::vector<DirEntry> list_directory(const std::string& path, bool show_hidden, bool* path_exists = nullptr);

// get_real_home_directory — reads PKEXEC_UID env var to find the original invoking user's home, falls back to current uid's home
std::string get_real_home_directory();

// create_symlink — creates a symlink to target_path inside containing_folder, auto-incrementing the name (_link, _link2...) on collision, returns true on success
bool create_symlink(const std::string& target_path, const std::string& containing_folder);

// FilePermissions — decoded rwx state for owner/group/other plus owner and group names
struct FilePermissions {
  std::string owner;
  std::string group;
  bool owner_read, owner_write, owner_execute;
  bool group_read, group_write, group_execute;
  bool other_read, other_write, other_execute;
};

// get_file_permissions — stats path and decodes its mode bits and owner/group names into a FilePermissions
FilePermissions get_file_permissions(const std::string& path);

// list_all_users — returns every username on the system from /etc/passwd
std::vector<std::string> list_all_users();

// list_all_groups — returns every group name on the system from /etc/group
std::vector<std::string> list_all_groups();

// set_file_permissions — applies the given owner/group and rwx bits to path (recursively if recursive is true and path is a folder), returns true on success
bool set_file_permissions(const std::string& path, const FilePermissions& perms, bool recursive);

// SymlinkResolveResult — result of checking whether a path is a symlink, and where it points
struct SymlinkResolveResult {
  bool is_symlink;
  bool broken;
  std::string target_path;
};

// resolve_symlink_target — checks if path is a symlink; if so, reads where it points and whether that target actually exists
SymlinkResolveResult resolve_symlink_target(const std::string& path);

// rename_path — renames/moves old_path to new_path, returns true on success
bool rename_path(const std::string& old_path, const std::string& new_path);

// delete_path — deletes path; recursively removes contents first if it's a folder, returns true on success
bool delete_path(const std::string& path);

// fl_handle_fr — lists the requested path and sends FL:FA (phone asked) or FL:FAA (android asked) reply back to sender via send_packet
void fl_handle_fr(const std::string& sender, const std::string& payload, bool fromAndroidRequest);

// register_file_browser_channel — creates the "com.ladmin/filebrowser" method channel and wires up its handler to all the functions in this file
void register_file_browser_channel(FlBinaryMessenger* messenger);

#endif  // FILE_BROWSER_H_