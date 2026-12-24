#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace atoms3r {

constexpr size_t   kDoorMaxFaces      = 20;
constexpr size_t   kFaceNameMaxBytes  = 32;   // 31 UTF-8 bytes + NUL
constexpr uint16_t kFaceMaxEmbedDim   = 512;
constexpr float    kFaceDefaultThresh = 0.58f;

struct FaceEntry {
  int      id = 0;
  char     name[kFaceNameMaxBytes]{};
  uint16_t dim = 0;
  float    embedding[kFaceMaxEmbedDim]{};
};

struct FaceSummary {
  int  id = 0;
  char name[kFaceNameMaxBytes]{};
};

struct FaceMatchResult {
  bool  matched = false;
  int   id = 0;
  char  name[kFaceNameMaxBytes]{};
  float conf = 0.0f;  // Normalized cosine similarity clamped to [0.0, 1.0]
};

enum class EnrollStatus {
  Ok = 0,
  Full,
  InvalidArg,
  StoreError,
};

// Persistence abstraction (NVS on ESP32-S3, injectable in-memory/file backend on host).
class IFacePersistBackend {
 public:
  virtual ~IFacePersistBackend() = default;
  virtual bool LoadAll(std::vector<FaceEntry>& out_entries, int& out_next_id) = 0;
  virtual bool SaveEntry(const FaceEntry& entry, int next_id) = 0;
  virtual bool DeleteEntry(int id) = 0;
  virtual bool ClearAll(int next_id) = 0;
};

class FaceStore {
 public:
  FaceStore() = default;
  ~FaceStore() = default;

  FaceStore(const FaceStore&) = delete;
  FaceStore& operator=(const FaceStore&) = delete;

  // Initializes store. If backend is nullptr:
  // - On ESP_PLATFORM: creates and opens NVS backend ("face_db").
  // - On host builds: runs purely in-memory.
  bool Init(IFacePersistBackend* backend = nullptr);

  EnrollStatus Enroll(const char* name, const float* embedding, uint16_t dim, int* out_id);
  bool Delete(int id);
  bool Clear();

  size_t Count() const;
  std::vector<FaceSummary> List() const;
  FaceMatchResult Match(const float* embedding, uint16_t dim, float threshold = kFaceDefaultThresh) const;

  static float CosineSimilarity(const float* a, const float* b, uint16_t dim);
  static bool NormalizeEmbedding(const float* src, uint16_t dim, float* dst);
  static void CopyUtf8Safe(char* dst, size_t dst_size, const char* src);

 private:
  mutable std::mutex mutex_;
  std::unique_ptr<IFacePersistBackend> owned_backend_;
  IFacePersistBackend* backend_ = nullptr;
  std::vector<FaceEntry> entries_;
  int next_id_ = 1;
  bool initialized_ = false;
};

}  // namespace atoms3r
