#ifndef FILE_TREE_SIDEBAR_H
#define FILE_TREE_SIDEBAR_H

// FileTreeSidebar: A file tree sidebar widget for nexus-agent.
// Built on nexustui's TreeView with custom filesystem population.
// Provides project navigation with click-to-open and git status indicators.
//
// Lazy population: only the direct children of a directory are ever read
// from disk, and only when the directory is first expanded (click or Enter).
// Eagerly walking the whole tree is not an option — a few hundred nodes under
// build/, .git/, node_modules/ alone would freeze startup for seconds while
// every TreeNode gets a Button.

#include <nexus_tui.hpp>
#include <filesystem>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace fs = std::filesystem;

namespace nexus {

// TreeView whose nodes are filesystem paths, populated on demand.
class GitAwareTreeView : public nexustui::TreeView {
 public:
  using GitStatusProvider = std::function<std::string(const fs::path&)>;

  GitAwareTreeView(const fs::path& root_dir, GitStatusProvider provider)
      : root_dir_(fs::absolute(root_dir)),
        git_status_provider_(std::move(provider)) {
    refresh();
  }

  // Rebuild the whole model from root_dir_ (drops expansion state). Only the
  // root's direct children are read; deeper levels load on demand.
  void refresh() {
    root_nodes.clear();

    nexustui::TreeNode root;
    root.label = root_dir_.filename().string();
    if (root.label.empty()) root.label = root_dir_.string();
    root.user_data = root_dir_.string();
    root.expanded = true;
    populate_children(root, root_dir_);
    root_nodes.push_back(std::move(root));

    // Leaf-node activation (Enter/click on a node with no children). nexustui
    // only dispatch on_submit for nodes whose `children` vector is empty,
    // which is exactly our not-yet-load marker for directories too: a dir
    // starts with empty children, submit-populates it. Populated dirs keep
    // their children, so they toggle expand/collapse normally afterwards.
    on_submit = [this](nexustui::TreeNode* node) {
      if (!node || node->user_data.empty()) return;
      std::error_code ec;
      if (fs::is_directory(fs::path(node->user_data), ec)) {
        populate_children(*node, fs::path(node->user_data));
        node->expanded = true;
        TreeView::refresh();  // rebuild rows with the new children
      } else if (on_file_selected) {
        on_file_selected(node->user_data);
      }
    };

    // Keep the base class rebuild — our shadowing is only for model reload.
    TreeView::refresh();
  }

  void setRootDir(const fs::path& root_dir) {
    root_dir_ = fs::absolute(root_dir);
    refresh();
  }

  std::function<void(const std::string&)> on_file_selected;

 private:
  fs::path root_dir_;
  GitStatusProvider git_status_provider_;

  // Entries that make the tree slow / noisy: never shown.
  static bool skip_entry(const fs::path& p) {
    const std::string name = p.filename().string();
    if (name.empty() || name[0] == '.') return true;  // .git, .cache, dotfiles
    if (name == "build" || name == "node_modules") return true;
    return false;
  }

  // Populate ONLY the direct children of `node` from `dir`. Directory nodes
  // are left with empty children (the lazy marker — populated on expansion).
  void populate_children(nexustui::TreeNode& node, const fs::path& dir) {
    node.children.clear();
    try {
      for (const auto& entry : fs::directory_iterator(dir)) {
        if (skip_entry(entry.path())) continue;

        nexustui::TreeNode child;
        child.user_data = entry.path().string();
        std::string status;
        if (git_status_provider_) status = git_status_provider_(entry.path());

        std::error_code ec;
        if (entry.is_directory(ec)) {
          child.icon = "\U0001F4C1";  // folder
        } else {
          child.icon = "\U0001F4C4";  // file
        }
        child.label = entry.path().filename().string() + status;
        node.children.push_back(std::move(child));
      }
    } catch (...) {
    }

    std::sort(node.children.begin(), node.children.end(),
              [](const nexustui::TreeNode& a, const nexustui::TreeNode& b) {
                bool a_is_dir = (a.icon == "\U0001F4C1");
                bool b_is_dir = (b.icon == "\U0001F4C1");
                if (a_is_dir != b_is_dir) return a_is_dir;
                return a.label < b.label;
              });
  }
};

class FileTreeSidebar : public nexustui::Container {
 public:
  using FileSelectedCallback = std::function<void(const fs::path&)>;
  using FileActionCallback = std::function<void(const fs::path&, const std::string&)>;

  FileTreeSidebar(nexustui::App* app, const fs::path& root_dir = ".");

  // Set the root directory to display
  void setRootDir(const fs::path& root_dir);

  // Get the current root directory
  const fs::path& getRootDir() const { return root_dir_; }

  // Callbacks
  void setOnFileSelected(FileSelectedCallback cb) { on_file_selected_ = std::move(cb); }
  void setOnFileAction(FileActionCallback cb) { on_file_action_ = std::move(cb); }

  // Refresh the file tree (e.g., after file operations)
  void refresh();

  // Git status integration
  void setShowGitStatus(bool show) { show_git_status_ = show; }
  void setGitStatus(const std::unordered_set<std::string>& modified,
                    const std::unordered_set<std::string>& added,
                    const std::unordered_set<std::string>& deleted,
                    const std::unordered_set<std::string>& untracked);

  // Focus handling
  void focusTree();

 protected:
  void layout() override;

 private:
  void buildTree();
  std::string getGitStatusChar(const fs::path& path) const;

  nexustui::App* app_;
  fs::path root_dir_;
  std::shared_ptr<GitAwareTreeView> tree_view_;

  FileSelectedCallback on_file_selected_;
  FileActionCallback on_file_action_;

  // Git status tracking
  bool show_git_status_ = true;
  std::unordered_set<std::string> git_modified_;
  std::unordered_set<std::string> git_added_;
  std::unordered_set<std::string> git_deleted_;
  std::unordered_set<std::string> git_untracked_;
};

}  // namespace nexus

#endif  // FILE_TREE_SIDEBAR_H
