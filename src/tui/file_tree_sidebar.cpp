#include "file_tree_sidebar.h"

namespace nexus {

FileTreeSidebar::FileTreeSidebar(nexustui::App* app, const fs::path& root_dir)
    : app_(app), root_dir_(fs::absolute(root_dir)) {
  focusable = true;
  tab_stop = false;  // reached via mouse, not Tab (input line owns Tab)
  buildTree();
  add(tree_view_);
}

void FileTreeSidebar::buildTree() {
  tree_view_ = std::make_shared<GitAwareTreeView>(root_dir_, [this](const fs::path& path) {
    return getGitStatusChar(path);
  });

  tree_view_->on_file_selected = [this](const std::string& path) {
    if (on_file_selected_) on_file_selected_(fs::path(path));
  };

  tree_view_->focusable = true;
  tree_view_->tab_stop = false;
}

void FileTreeSidebar::setRootDir(const fs::path& root_dir) {
  root_dir_ = fs::absolute(root_dir);
  buildTree();
  children_.clear();
  add(tree_view_);
}

void FileTreeSidebar::layout() {
  if (tree_view_) {
    tree_view_->x = x;
    tree_view_->y = y;
    tree_view_->width = width;
    tree_view_->height = height;
    tree_view_->layout();
  }
}

void FileTreeSidebar::refresh() {
  if (tree_view_) {
    tree_view_->refresh();
  }
}

void FileTreeSidebar::setGitStatus(const std::unordered_set<std::string>& modified,
                                   const std::unordered_set<std::string>& added,
                                   const std::unordered_set<std::string>& deleted,
                                   const std::unordered_set<std::string>& untracked) {
  git_modified_ = modified;
  git_added_ = added;
  git_deleted_ = deleted;
  git_untracked_ = untracked;

  // Trigger a refresh of the display
  if (tree_view_) {
    tree_view_->refresh();
  }
}

std::string FileTreeSidebar::getGitStatusChar(const fs::path& path) const {
  if (!show_git_status_) return "";

  std::string rel_path;
  try {
    rel_path = fs::relative(path, root_dir_).generic_string();
  } catch (...) {
    rel_path = path.generic_string();
  }

  if (git_modified_.count(rel_path)) return " M";
  if (git_added_.count(rel_path)) return " A";
  if (git_deleted_.count(rel_path)) return " D";
  if (git_untracked_.count(rel_path)) return " ?";

  // Check parent directories for modified status (recursive)
  fs::path parent = path.parent_path();
  while (parent != root_dir_ && parent != fs::path(".")) {
    try {
      std::string parent_rel = fs::relative(parent, root_dir_).generic_string();
      if (git_modified_.count(parent_rel)) return " M";
    } catch (...) {}
    parent = parent.parent_path();
  }

  return "";
}

void FileTreeSidebar::focusTree() {
  if (tree_view_) {
    tree_view_->set_focus(true);
  }
}

}  // namespace nexus