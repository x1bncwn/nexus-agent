// The atomic-swap config writer — see config_writer.h for the contract.
// The config-interface pass, Task 1 (plans/2026-12-22-config-interface-pass-plan.md).
#include "core/config_writer.h"

#include <fcntl.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>

#include "core/json_util.h"

namespace nexus {
namespace {

/// Read the whole file as bytes. False on any I/O failure (a missing file
/// included — the caller treats that as an error, never a create).
bool readAllBytes(const std::string& path, std::string& out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  std::ostringstream ss;
  ss << in.rdbuf();
  if (in.bad()) return false;
  out = ss.str();
  return true;
}

/// fsync the DIRECTORY containing `path` — the completion of the atomic
/// rename pattern: the rename's metadata must reach the disk too, or a
/// power loss right after the rename can revert to the old file. (The file
/// itself is fsynced by writeAllBytesDurable; this syncs the entry.)
bool fsyncDirectory(const std::string& path) {
  const std::string::size_type slash = path.find_last_of('/');
  const std::string dir =
      (slash == std::string::npos) ? std::string(".") : path.substr(0, slash);
  const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
  if (fd < 0) return false;
  const bool ok = ::fsync(fd) == 0;
  ::close(fd);
  return ok;
}

/// Write `bytes` to `path` (truncate) + fsync — the durable write the
/// rename-then-delete sequence needs (a crash after the rename must not
/// leave the new file's contents unsynced).
bool writeAllBytesDurable(const std::string& path, const std::string& bytes) {
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  const std::size_t wrote =
      bytes.empty()
          ? 0u
          : std::fwrite(bytes.data(), 1, bytes.size(), f);
  if (wrote != bytes.size()) {
    std::fclose(f);
    return false;
  }
  if (::fsync(::fileno(f)) != 0) {
    std::fclose(f);
    return false;
  }
  return std::fclose(f) == 0;
}

/// The core/config.cpp namespace carries its own Logger; the writer logs
/// nothing itself (the caller logs `err` loudly — the design: "the
/// operator must never see a silent config loss" fires at the call site).

/// Parse a path segment as an ARRAY index: all digits, no sign, bounded
/// (SizeType is 32-bit; a segment beyond it is not an index). False on a
/// non-numeric segment.
bool parsePathIndex(const std::string& s, rapidjson::SizeType* out) {
  if (s.empty()) return false;
  std::uint64_t v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + static_cast<unsigned>(c - '0');
    if (v > 0x7fffffffu) return false;  // beyond SizeType's practical range
  }
  *out = static_cast<rapidjson::SizeType>(v);
  return true;
}

}  // namespace

bool applyConfigPatches(rapidjson::Document& doc,
                        const std::vector<ConfigPatch>& patches,
                        std::string& err) {
  err.clear();
  for (const ConfigPatch& p : patches) {
    if (p.path.empty()) {
      err = "patch path is empty (a patch must name a member)";
      return false;
    }
    // Walk the path to the PARENT of the leaf. Objects are addressed by
    // member name (a missing intermediate member is CREATED — a UI write
    // may address a key the baseline file does not carry yet, e.g.
    // role_models on a config written before the key existed); ARRAYS by
    // numeric index (the /config browser addresses provider knobs through
    // the providers array). Traversing through a scalar is a FAILURE —
    // the operator's config must not mutate on a misaddressed patch.
    rapidjson::Value* node = &doc;
    for (std::size_t i = 0; i + 1 < p.path.size(); ++i) {
      if (node->IsObject()) {
        auto it = node->FindMember(p.path[i].c_str());
        if (it == node->MemberEnd()) {
          rapidjson::Value key(p.path[i].c_str(),
                               static_cast<rapidjson::SizeType>(
                                   p.path[i].size()),
                               doc.GetAllocator());
          rapidjson::Value obj(rapidjson::kObjectType);
          node->AddMember(key, obj, doc.GetAllocator());
          it = node->FindMember(p.path[i].c_str());
        }
        node = &it->value;
      } else if (node->IsArray()) {
        rapidjson::SizeType idx = 0;
        if (!parsePathIndex(p.path[i], &idx) || idx >= node->Size()) {
          err = "array path segment '" + p.path[i] +
                "' is not an in-range index";
          return false;
        }
        node = &(*node)[idx];
      } else {
        err = "patch path traverses a non-object at '" + p.path[i] + "'";
        return false;
      }
    }
    const std::string& leaf = p.path.back();
    if (node->IsObject()) {
      if (p.remove) {
        // A missing key is a NO-OP SUCCESS (removing what a previous pick
        // already cleared — the writer is idempotent on the owned surface).
        auto it = node->FindMember(leaf.c_str());
        if (it != node->MemberEnd()) node->EraseMember(it);
        continue;
      }
      auto it = node->FindMember(leaf.c_str());
      if (it != node->MemberEnd()) {
        // Replace, order preserved. DEEP COPY: the patch list is never
        // consumed (the /config save validates with the list, then writes
        // with the SAME list).
        it->value.CopyFrom(p.value, doc.GetAllocator());
        continue;
      }
      rapidjson::Value key(leaf.c_str(),
                           static_cast<rapidjson::SizeType>(leaf.size()),
                           doc.GetAllocator());
      rapidjson::Value copied;
      copied.CopyFrom(p.value, doc.GetAllocator());
      node->AddMember(key, copied, doc.GetAllocator());
    } else if (node->IsArray()) {
      if (p.remove) {
        // Refused: erasing an element renumbers every later index — a
        // silent corruption of the addressed surface. Removal is for
        // OBJECT members only.
        err = "cannot remove an array element through a patch path "
              "(indices would renumber)";
        return false;
      }
      rapidjson::SizeType idx = 0;
      if (!parsePathIndex(leaf, &idx) || idx >= node->Size()) {
        err = "array index '" + leaf + "' is not in range";
        return false;
      }
      (*node)[idx].CopyFrom(p.value, doc.GetAllocator());
    } else {
      err = "patch path traverses a non-object at '" + leaf + "'";
      return false;
    }
  }
  return true;
}

bool saveConfigKeys(const std::string& path,
                     std::vector<ConfigPatch> patches, std::string& err) {
  err.clear();
  // 1. The original bytes — a MISSING file is an error, never a create.
  std::string original;
  if (!readAllBytes(path, original)) {
    err = "cannot read the config file: " + path;
    return false;
  }
  const std::string bak = path + ".bak";
  const std::string tmp = path + ".new";

  // 2. The transient backup: the original bytes, verbatim.
  if (!writeAllBytesDurable(bak, original)) {
    err = "cannot write the transient backup: " + bak;
    return false;
  }

  // 3. Parse the ORIGINAL bytes (the typed-parse contract: a JSON OBJECT).
  rapidjson::Document doc;
  if (!parseJsonObject(original, doc, &err)) {
    err = "the config file is not a JSON object: " + err;
    ::unlink(bak.c_str());
    return false;
  }

  // 4. Apply the owned-key patches (any failure leaves the .bak for the
  //    restore below — the original is untouched until the rename). The
  //    SAME public apply the /config validation gate uses — one walk
  //    implementation, one set of path semantics.
  if (!applyConfigPatches(doc, patches, err)) {
    err = "patch did not apply: " + err;
    ::unlink(bak.c_str());   // the original file was never touched
    return false;
  }

  // 5. Serialize: PrettyWriter, 2-space (the operator's file's shape).
  std::string out;
  {
    rapidjson::StringBuffer sb;
    rapidjson::PrettyWriter<rapidjson::StringBuffer> writer(sb);
    writer.SetIndent(' ', 2);
    if (!doc.Accept(writer)) {
      err = "serialization failed";
      ::unlink(bak.c_str());
      return false;
    }
    out = sb.GetString();
  }

  // 6. The atomic swap: .new + fsync + rename — the ONE commit point.
  if (!writeAllBytesDurable(tmp, out)) {
    err = "cannot write the staging file: " + tmp;
    ::unlink(bak.c_str());
    return false;
  }
  if (::rename(tmp.c_str(), path.c_str()) != 0) {
    err = "the atomic rename failed: " + tmp + " -> " + path;
    ::unlink(tmp.c_str());
    ::unlink(bak.c_str());
    return false;
  }
  // The rename's METADATA must be durable too (a power loss right after
  // the rename can otherwise revert to the old file) — fsync the directory,
  // BEST-EFFORT: the rename is the commit point and already succeeded, so a
  // failed sync is a durability caveat, not a write failure (the writer
  // stays Logger-free; the config is correct on disk either way).
  (void)fsyncDirectory(path);

  // 7. Success: the backup goes away (transient by design — "no clutter").
  ::unlink(bak.c_str());
  return true;
}

}  // namespace nexus
