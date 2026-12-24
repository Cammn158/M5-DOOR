#include "face_store.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#endif

namespace atoms3r {

namespace {

#ifdef ESP_PLATFORM
constexpr const char* kTag = "face_store";
constexpr const char* kNvsNamespace = "face_db";
constexpr uint32_t kNvsMetaMagic = 0x46444231u;  // "FDB1"
constexpr uint32_t kNvsMetaVersion = 1u;

struct NvsMetaBlob {
  uint32_t magic;
  uint32_t version;
  int32_t  next_id;
  uint8_t  count;
  uint8_t  reserved[3];
  int32_t  ids[kDoorMaxFaces];
};

struct NvsFaceHeader {
  int32_t  id;
  uint16_t dim;
  uint16_t reserved;
  char     name[kFaceNameMaxBytes];
};

class NvsFacePersistBackend final : public IFacePersistBackend {
 public:
  NvsFacePersistBackend() = default;
  ~NvsFacePersistBackend() override {
    if (opened_) {
      nvs_close(handle_);
      opened_ = false;
    }
  }

  bool Open() {
    if (opened_) return true;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &handle_);
    if (err != ESP_OK) {
      ESP_LOGE(kTag, "nvs_open(%s) failed: %s", kNvsNamespace, esp_err_to_name(err));
      return false;
    }
    opened_ = true;
    return true;
  }

  bool LoadAll(std::vector<FaceEntry>& out_entries, int& out_next_id) override {
    out_entries.clear();
    out_next_id = 1;
    if (!Open()) return false;

    NvsMetaBlob meta{};
    size_t meta_size = sizeof(meta);
    esp_err_t err = nvs_get_blob(handle_, "meta", &meta, &meta_size);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
      return true;
    }
    if (err != ESP_OK || meta_size != sizeof(meta) ||
        meta.magic != kNvsMetaMagic || meta.version != kNvsMetaVersion) {
      ESP_LOGW(kTag, "Invalid/corrupt face_db meta (err=%s), resetting metadata",
               esp_err_to_name(err));
      return true;
    }

    const size_t count = std::min<size_t>(meta.count, kDoorMaxFaces);
    int max_seen_id = 0;
    std::vector<uint8_t> buf(sizeof(NvsFaceHeader) + kFaceMaxEmbedDim * sizeof(float));

    for (size_t i = 0; i < count; ++i) {
      const int32_t id = meta.ids[i];
      if (id <= 0) continue;

      char key[16];
      std::snprintf(key, sizeof(key), "f_%ld", static_cast<long>(id));
      size_t blob_size = buf.size();
      err = nvs_get_blob(handle_, key, buf.data(), &blob_size);
      if (err != ESP_OK || blob_size < sizeof(NvsFaceHeader)) {
        ESP_LOGW(kTag, "Skipping missing/corrupt entry %s (%s)", key, esp_err_to_name(err));
        continue;
      }

      NvsFaceHeader hdr{};
      std::memcpy(&hdr, buf.data(), sizeof(hdr));
      if (hdr.id != id || hdr.dim == 0 || hdr.dim > kFaceMaxEmbedDim) {
        ESP_LOGW(kTag, "Skipping invalid face header for %s", key);
        continue;
      }
      const size_t expected_size = sizeof(NvsFaceHeader) + static_cast<size_t>(hdr.dim) * sizeof(float);
      if (blob_size != expected_size) {
        ESP_LOGW(kTag, "Size mismatch for %s (%u vs %u)", key,
                 static_cast<unsigned>(blob_size), static_cast<unsigned>(expected_size));
        continue;
      }

      FaceEntry entry{};
      entry.id = hdr.id;
      FaceStore::CopyUtf8Safe(entry.name, sizeof(entry.name), hdr.name);
      entry.dim = hdr.dim;

      std::vector<float> raw_embed(hdr.dim);
      std::memcpy(raw_embed.data(), buf.data() + sizeof(NvsFaceHeader), hdr.dim * sizeof(float));
      if (!FaceStore::NormalizeEmbedding(raw_embed.data(), hdr.dim, entry.embedding)) {
        ESP_LOGW(kTag, "Zero/NaN embedding in %s, skipping", key);
        continue;
      }

      out_entries.push_back(entry);
      if (entry.id > max_seen_id) max_seen_id = entry.id;
    }

    out_next_id = std::max<int>(meta.next_id, max_seen_id + 1);
    return true;
  }

  bool SaveEntry(const FaceEntry& entry, int next_id) override {
    if (!Open()) return false;

    NvsMetaBlob meta{};
    size_t meta_size = sizeof(meta);
    esp_err_t err = nvs_get_blob(handle_, "meta", &meta, &meta_size);
    if (err != ESP_OK || meta_size != sizeof(meta) ||
        meta.magic != kNvsMetaMagic || meta.version != kNvsMetaVersion) {
      std::memset(&meta, 0, sizeof(meta));
      meta.magic = kNvsMetaMagic;
      meta.version = kNvsMetaVersion;
    }

    // Write face blob first
    char key[16];
    std::snprintf(key, sizeof(key), "f_%d", entry.id);
    const size_t blob_size = sizeof(NvsFaceHeader) + static_cast<size_t>(entry.dim) * sizeof(float);
    std::vector<uint8_t> buf(blob_size);
    NvsFaceHeader hdr{};
    hdr.id = entry.id;
    hdr.dim = entry.dim;
    FaceStore::CopyUtf8Safe(hdr.name, sizeof(hdr.name), entry.name);
    std::memcpy(buf.data(), &hdr, sizeof(hdr));
    std::memcpy(buf.data() + sizeof(hdr), entry.embedding, static_cast<size_t>(entry.dim) * sizeof(float));

    err = nvs_set_blob(handle_, key, buf.data(), blob_size);
    if (err != ESP_OK) {
      ESP_LOGE(kTag, "nvs_set_blob(%s) failed: %s", key, esp_err_to_name(err));
      return false;
    }

    // Update meta ID list if not already present
    bool exists = false;
    const size_t cur_count = std::min<size_t>(meta.count, kDoorMaxFaces);
    for (size_t i = 0; i < cur_count; ++i) {
      if (meta.ids[i] == entry.id) {
        exists = true;
        break;
      }
    }
    if (!exists) {
      if (cur_count >= kDoorMaxFaces) return false;
      meta.ids[cur_count] = entry.id;
      meta.count = static_cast<uint8_t>(cur_count + 1);
    }
    meta.next_id = next_id;

    err = nvs_set_blob(handle_, "meta", &meta, sizeof(meta));
    if (err != ESP_OK) {
      ESP_LOGE(kTag, "nvs_set_blob(meta) failed: %s", esp_err_to_name(err));
      return false;
    }
    return nvs_commit(handle_) == ESP_OK;
  }

  bool DeleteEntry(int id) override {
    if (!Open()) return false;

    NvsMetaBlob meta{};
    size_t meta_size = sizeof(meta);
    esp_err_t err = nvs_get_blob(handle_, "meta", &meta, &meta_size);
    if (err != ESP_OK || meta_size != sizeof(meta) || meta.magic != kNvsMetaMagic) {
      return false;
    }

    char key[16];
    std::snprintf(key, sizeof(key), "f_%d", id);
    nvs_erase_key(handle_, key);

    uint8_t new_count = 0;
    const size_t cur_count = std::min<size_t>(meta.count, kDoorMaxFaces);
    for (size_t i = 0; i < cur_count; ++i) {
      if (meta.ids[i] != id) {
        meta.ids[new_count++] = meta.ids[i];
      }
    }
    for (size_t i = new_count; i < kDoorMaxFaces; ++i) {
      meta.ids[i] = 0;
    }
    meta.count = new_count;

    err = nvs_set_blob(handle_, "meta", &meta, sizeof(meta));
    if (err != ESP_OK) return false;
    return nvs_commit(handle_) == ESP_OK;
  }

  bool ClearAll(int next_id) override {
    if (!Open()) return false;
    esp_err_t err = nvs_erase_all(handle_);
    if (err != ESP_OK) return false;

    NvsMetaBlob meta{};
    meta.magic = kNvsMetaMagic;
    meta.version = kNvsMetaVersion;
    meta.next_id = next_id;
    meta.count = 0;
    err = nvs_set_blob(handle_, "meta", &meta, sizeof(meta));
    if (err != ESP_OK) return false;
    return nvs_commit(handle_) == ESP_OK;
  }

 private:
  nvs_handle_t handle_ = 0;
  bool opened_ = false;
};
#endif

bool IsWhitespaceOnly(const char* s) {
  if (!s || *s == '\0') return true;
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p; ++p) {
    if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') return false;
  }
  return true;
}

}  // namespace

void FaceStore::CopyUtf8Safe(char* dst, size_t dst_size, const char* src) {
  if (!dst || dst_size == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  const size_t max_copy = dst_size - 1;
  size_t len = std::strlen(src);
  if (len > max_copy) {
    len = max_copy;
    // Do not split a multi-byte UTF-8 character at the boundary
    while (len > 0 && (static_cast<unsigned char>(src[len]) & 0xC0u) == 0x80u) {
      --len;
    }
  }
  std::memcpy(dst, src, len);
  dst[len] = '\0';
}

bool FaceStore::NormalizeEmbedding(const float* src, uint16_t dim, float* dst) {
  if (!src || !dst || dim == 0 || dim > kFaceMaxEmbedDim) return false;
  double norm_sq = 0.0;
  for (uint16_t i = 0; i < dim; ++i) {
    const float v = src[i];
    if (!std::isfinite(v)) return false;
    norm_sq += static_cast<double>(v) * static_cast<double>(v);
  }
  if (norm_sq <= 1e-12) return false;
  const double inv_norm = 1.0 / std::sqrt(norm_sq);
  for (uint16_t i = 0; i < dim; ++i) {
    dst[i] = static_cast<float>(static_cast<double>(src[i]) * inv_norm);
  }
  return true;
}

float FaceStore::CosineSimilarity(const float* a, const float* b, uint16_t dim) {
  if (!a || !b || dim == 0) return 0.0f;
  double dot = 0.0;
  double norm_a = 0.0;
  double norm_b = 0.0;
  for (uint16_t i = 0; i < dim; ++i) {
    const float va = a[i];
    const float vb = b[i];
    if (!std::isfinite(va) || !std::isfinite(vb)) return 0.0f;
    dot += static_cast<double>(va) * static_cast<double>(vb);
    norm_a += static_cast<double>(va) * static_cast<double>(va);
    norm_b += static_cast<double>(vb) * static_cast<double>(vb);
  }
  if (norm_a <= 1e-12 || norm_b <= 1e-12) return 0.0f;
  const double cos_val = dot / (std::sqrt(norm_a) * std::sqrt(norm_b));
  if (cos_val <= 0.0) return 0.0f;
  if (cos_val >= 1.0) return 1.0f;
  return static_cast<float>(cos_val);
}

bool FaceStore::Init(IFacePersistBackend* backend) {
  std::lock_guard<std::mutex> lock(mutex_);
  entries_.clear();
  next_id_ = 1;
  owned_backend_.reset();
  backend_ = backend;

#ifdef ESP_PLATFORM
  if (!backend_) {
    owned_backend_ = std::make_unique<NvsFacePersistBackend>();
    backend_ = owned_backend_.get();
  }
#endif

  if (backend_) {
    if (!backend_->LoadAll(entries_, next_id_)) {
      initialized_ = false;
      return false;
    }
    if (entries_.size() > kDoorMaxFaces) {
      entries_.resize(kDoorMaxFaces);
    }
    std::sort(entries_.begin(), entries_.end(),
              [](const FaceEntry& lhs, const FaceEntry& rhs) { return lhs.id < rhs.id; });
    if (next_id_ <= 0) next_id_ = 1;
  }

  initialized_ = true;
  return true;
}

EnrollStatus FaceStore::Enroll(const char* name, const float* embedding, uint16_t dim, int* out_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (out_id) *out_id = 0;

  if (!initialized_) return EnrollStatus::StoreError;
  if (entries_.size() >= kDoorMaxFaces) return EnrollStatus::Full;
  if (IsWhitespaceOnly(name) || !embedding || dim == 0 || dim > kFaceMaxEmbedDim) {
    return EnrollStatus::InvalidArg;
  }

  FaceEntry entry{};
  if (!NormalizeEmbedding(embedding, dim, entry.embedding)) {
    return EnrollStatus::InvalidArg;
  }

  // Assign a unique positive ID
  int assigned_id = next_id_ > 0 ? next_id_ : 1;
  while (true) {
    bool conflict = false;
    for (const auto& existing : entries_) {
      if (existing.id == assigned_id) {
        conflict = true;
        break;
      }
    }
    if (!conflict) break;
    ++assigned_id;
  }

  entry.id = assigned_id;
  entry.dim = dim;
  CopyUtf8Safe(entry.name, sizeof(entry.name), name);

  const int new_next_id = assigned_id + 1;
  if (backend_ && !backend_->SaveEntry(entry, new_next_id)) {
    return EnrollStatus::StoreError;
  }

  next_id_ = new_next_id;
  entries_.push_back(entry);
  if (out_id) *out_id = assigned_id;
  return EnrollStatus::Ok;
}

bool FaceStore::Delete(int id) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!initialized_ || id <= 0) return false;

  auto it = std::find_if(entries_.begin(), entries_.end(),
                         [id](const FaceEntry& e) { return e.id == id; });
  if (it == entries_.end()) return false;

  if (backend_ && !backend_->DeleteEntry(id)) {
    return false;
  }
  entries_.erase(it);
  return true;
}

bool FaceStore::Clear() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!initialized_) return false;

  if (backend_ && !backend_->ClearAll(1)) {
    return false;
  }
  entries_.clear();
  next_id_ = 1;
  return true;
}

size_t FaceStore::Count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return entries_.size();
}

std::vector<FaceSummary> FaceStore::List() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<FaceSummary> out;
  out.reserve(entries_.size());
  for (const auto& e : entries_) {
    FaceSummary s{};
    s.id = e.id;
    std::memcpy(s.name, e.name, sizeof(s.name));
    out.push_back(s);
  }
  return out;
}

FaceMatchResult FaceStore::Match(const float* embedding, uint16_t dim, float threshold) const {
  std::lock_guard<std::mutex> lock(mutex_);
  FaceMatchResult best{};
  if (!initialized_ || !embedding || dim == 0 || dim > kFaceMaxEmbedDim || entries_.empty()) {
    return best;
  }

  const float clamped_thresh = std::clamp(threshold, 0.0f, 1.0f);
  float best_conf = -1.0f;
  const FaceEntry* best_entry = nullptr;

  for (const auto& entry : entries_) {
    if (entry.dim != dim) continue;
    const float conf = CosineSimilarity(embedding, entry.embedding, dim);
    if (conf > best_conf) {
      best_conf = conf;
      best_entry = &entry;
    }
  }

  if (!best_entry) return best;

  best.conf = std::clamp(best_conf, 0.0f, 1.0f);
  best.matched = (best.conf >= clamped_thresh);
  if (best.matched) {
    best.id = best_entry->id;
    std::memcpy(best.name, best_entry->name, sizeof(best.name));
  }
  return best;
}

}  // namespace atoms3r
