#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <sol/sol.hpp>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ECS/Entity.h"
#include "UI/OssParser.h"
#include "UI/OxmlParser.h"

class AssetManager;
class AssetPak;
class Registry;

struct UIDiagnostics {
  std::string lastError{};
  std::string lastErrorFile{};
  std::vector<std::string> watchedFiles{};
  std::uint64_t reloadCount = 0;
  int lastErrorLine = 0;
  bool lastParseOk = true;
};

struct UIDocumentCacheStats {
  std::uint64_t oxmlHits = 0;
  std::uint64_t oxmlMisses = 0;
  std::uint64_t ossHits = 0;
  std::uint64_t ossMisses = 0;
  std::size_t oxmlEntryCount = 0;
  std::size_t ossEntryCount = 0;
};

struct UIReactiveRefreshStats {
  std::uint64_t keyedRefreshCalls = 0;
  std::uint64_t fullRefreshCalls = 0;
  std::uint64_t entriesEvaluated = 0;
};

#ifndef OCTARINE_SHIPPED
struct OxmlContract;
#endif

class UIRuntime {
 public:
  UIRuntime(sol::state* lua, Registry* registry, AssetManager* assetManager);

  void InstallLuaFunctions(sol::table& uiTable);

  [[nodiscard]] sol::object Mount(const sol::object& sourceObj, const sol::optional<sol::table>& opts);
  [[nodiscard]] sol::table CreateObservable(const sol::table& rawTable);
  void RegisterWidget(const std::string& name, const sol::table& descriptor);

  void PollHotReload(float deltaTime = 0.0f, float pollIntervalSeconds = 0.0f);

  [[nodiscard]] static int ValidateCatalogUI(const AssetManager& assetManager);

  [[nodiscard]] sol::state* GetLua() const { return lua_; }
  [[nodiscard]] Registry* GetRegistry() const { return registry_; }
  [[nodiscard]] AssetManager* GetAssetManager() const;

  [[nodiscard]] std::optional<std::string> ReadTextAsset(const std::string& pathOrId,
                                                         std::string* outResolvedPath = nullptr) const;
  [[nodiscard]] const sol::table* FindCustomWidget(const std::string& name) const;

  struct MountedViewDebugInfo {
    uint64_t id = 0;
    std::string sourcePath{};
    std::vector<std::string> watchedFiles{};
    bool isMounted = false;
  };
  [[nodiscard]] std::vector<MountedViewDebugInfo> GetMountedViewsDebugInfo() const;
  [[nodiscard]] std::optional<uint64_t> FindViewIdByRoot(Entity rootEntity) const;
  [[nodiscard]] bool IsViewMounted(uint64_t id) const;
  [[nodiscard]] Entity GetViewRoot(uint64_t id) const;
  void UnmountView(uint64_t id);
  void UnmountAllViews();
  void ClearCustomWidgets();
  [[nodiscard]] std::vector<std::pair<uint64_t, bool>> SetNonPreviewViewsInert(uint64_t previewViewId, bool inert);
  void RestoreViewsInert(const std::vector<std::pair<uint64_t, bool>>& prevStates);

  [[nodiscard]] const UIDiagnostics& GetDiagnostics() const noexcept { return diagnostics_; }
  void RecordDiagnosticsError(std::string file, int line, std::string error);
  void RecordDiagnosticsSuccess(std::vector<std::string> watchedFiles, bool isReload);

  void ClearDocumentCaches();
  [[nodiscard]] UIDocumentCacheStats GetDocumentCacheStats() const noexcept;
  [[nodiscard]] UIReactiveRefreshStats GetReactiveRefreshStats() const noexcept { return refresh_stats_; }
  void ResetReactiveRefreshStats() noexcept { refresh_stats_ = {}; }
  void RecordReactiveRefresh(bool isFullRefresh, std::uint64_t entriesEvaluated) noexcept;

  struct CachedOxmlLoadResult {
    std::shared_ptr<const OxmlDocument> document{};
    std::shared_ptr<const std::vector<std::string>> staticAssetIds{};
    std::string resolvedPath{};
    std::string error{};
    std::uint64_t generation = 0;
    int errorLine = 0;
    bool ok = false;
    bool missing = false;
  };

  struct CachedOssLoadResult {
    std::shared_ptr<const OssStylesheet> stylesheet{};
    std::shared_ptr<const std::vector<std::string>> staticAssetIds{};
    std::string resolvedPath{};
    std::string error{};
    std::uint64_t generation = 0;
    int errorLine = 0;
    bool ok = false;
    bool missing = false;
  };

  [[nodiscard]] CachedOxmlLoadResult LoadCachedOxmlFile(const std::string& pathOrId, bool bypassCache = false);
  [[nodiscard]] CachedOxmlLoadResult LoadCachedInlineOxml(std::string_view xmlText);
  [[nodiscard]] CachedOssLoadResult LoadCachedOssFile(const std::string& pathOrId, bool bypassCache = false);
  [[nodiscard]] CachedOssLoadResult LoadCachedInlineOss(std::string_view ossText);
  [[nodiscard]] std::pair<std::shared_ptr<const OssStylesheet>, std::shared_ptr<const std::vector<std::string>>>
  ResolveMergedStylesheet(const std::vector<CachedOssLoadResult>& parts);

  bool ReloadMountedView(uint64_t id);
#ifndef OCTARINE_SHIPPED
  [[nodiscard]] bool InspectMountedViewContract(uint64_t id, OxmlContract& outContract) const;
  bool SetMountedViewParam(uint64_t id, const std::string& name, const std::string& value);
  [[nodiscard]] sol::object GetMountedViewParams(uint64_t id) const;
  bool InvokeMountedViewController(uint64_t id, const std::string& methodName);
#endif
  void ReloadAllMountedViews();

 private:
  enum class CachedSourceKind : std::uint8_t {
    LooseFile = 0,
    AssetPakEntry = 1,
  };

  struct CachedFileStamp {
    std::filesystem::file_time_type mtime{};
    std::uintmax_t fileSize = 0;
    const void* pakIdentity = nullptr;
    std::uint64_t pakOpenGeneration = 0;
    std::size_t pakMappedSize = 0;
    std::size_t pakEntryCount = 0;
    std::uint32_t pakVersion = 0;
    CachedSourceKind kind = CachedSourceKind::LooseFile;
    bool pakEncrypted = false;

    [[nodiscard]] bool operator==(const CachedFileStamp& other) const noexcept = default;

    [[nodiscard]] static CachedFileStamp ForLooseFile(const std::filesystem::file_time_type t,
                                                      const std::uintmax_t sz) noexcept {
      CachedFileStamp s{};
      s.mtime = t;
      s.fileSize = sz;
      s.kind = CachedSourceKind::LooseFile;
      return s;
    }

    [[nodiscard]] static CachedFileStamp ForPak(const void* id, const std::uint64_t openGen,
                                                const std::size_t mappedSize, const std::size_t entryCount,
                                                const std::uint32_t version, const bool encrypted) noexcept {
      CachedFileStamp s{};
      s.pakIdentity = id;
      s.pakOpenGeneration = openGen;
      s.pakMappedSize = mappedSize;
      s.pakEntryCount = entryCount;
      s.pakVersion = version;
      s.kind = CachedSourceKind::AssetPakEntry;
      s.pakEncrypted = encrypted;
      return s;
    }
  };

  [[nodiscard]] static CachedFileStamp MakeFileStamp(const AssetPak* pak, std::filesystem::file_time_type mtime,
                                                     std::uintmax_t fileSize) noexcept;

  struct CachedOxmlFileEntry {
    CachedFileStamp stamp{};
    std::shared_ptr<const OxmlDocument> document{};
    std::shared_ptr<const std::vector<std::string>> staticAssetIds{};
    std::uint64_t generation = 0;
    std::uint64_t lastUsedTick = 0;
  };

  struct CachedOssFileEntry {
    CachedFileStamp stamp{};
    std::shared_ptr<const OssStylesheet> stylesheet{};
    std::shared_ptr<const std::vector<std::string>> staticAssetIds{};
    std::uint64_t generation = 0;
    std::uint64_t lastUsedTick = 0;
  };

  struct CachedInlineOxmlEntry {
    std::string sourceText{};
    std::shared_ptr<const OxmlDocument> document{};
    std::shared_ptr<const std::vector<std::string>> staticAssetIds{};
    std::uint64_t generation = 0;
    std::uint64_t lastUsedTick = 0;
  };

  struct CachedInlineOssEntry {
    std::string sourceText{};
    std::shared_ptr<const OssStylesheet> stylesheet{};
    std::shared_ptr<const std::vector<std::string>> staticAssetIds{};
    std::uint64_t generation = 0;
    std::uint64_t lastUsedTick = 0;
  };

  struct CachedMergedOssEntry {
    std::vector<std::uint64_t> componentGenerations{};
    std::shared_ptr<const OssStylesheet> stylesheet{};
    std::shared_ptr<const std::vector<std::string>> staticAssetIds{};
    std::uint64_t lastUsedTick = 0;
  };

  sol::state* lua_{nullptr};
  Registry* registry_{nullptr};
  AssetManager* asset_manager_{nullptr};

  std::unordered_map<std::string, sol::table> custom_widgets_{};

  struct MountedViewRecord {
    uint64_t id = 0;
    std::string sourcePath{};
    std::vector<std::string> watchedFiles{};
    std::unordered_map<std::string, std::filesystem::file_time_type> lastWriteTimes{};
    std::function<bool()> isMountedFn{};
    std::function<Entity()> rootEntityFn{};
    std::function<bool()> isInertFn{};
    std::function<void(bool)> setInertFn{};
    std::function<void()> unmountFn{};
    std::function<bool(const std::shared_ptr<MountedViewRecord>&, bool)> reloadFn{};
#ifndef OCTARINE_SHIPPED
    std::function<bool(OxmlContract&)> inspectContractFn{};
    std::function<bool(const std::string&, const std::string&)> setParamFn{};
    std::function<sol::object()> getParamsFn{};
    std::function<bool(const std::string&)> invokeControllerFn{};
#endif
  };
  uint64_t RegisterMountedViewWatch(const std::string& sourceStr, std::vector<std::string> watchedPaths,
                                    const std::shared_ptr<void>& viewErased, const std::optional<Entity>& parentEntity);
  void WireMountedViewLifecycleCallbacks(MountedViewRecord& rec, const std::shared_ptr<void>& viewErased,
                                         const std::string& sourceStr, const std::optional<Entity>& parentEntity);
#ifndef OCTARINE_SHIPPED
  void WireMountedViewPreviewCallbacks(MountedViewRecord& rec, const std::shared_ptr<void>& viewErased);
#endif
  std::vector<std::shared_ptr<MountedViewRecord>> mounted_views_{};
  UIDiagnostics diagnostics_{};
  std::unordered_map<std::string, CachedOxmlFileEntry> oxml_file_cache_{};
  std::unordered_map<std::uint64_t, CachedInlineOxmlEntry> oxml_inline_cache_{};
  std::unordered_map<std::string, CachedOssFileEntry> oss_file_cache_{};
  std::unordered_map<std::uint64_t, CachedInlineOssEntry> oss_inline_cache_{};
  std::unordered_map<std::uint64_t, CachedMergedOssEntry> merged_oss_cache_{};
  UIDocumentCacheStats doc_cache_stats_{};
  UIReactiveRefreshStats refresh_stats_{};
  uint64_t next_view_id_{1};
  std::uint64_t cache_tick_{0};
  std::uint64_t cache_generation_{0};
  float hot_reload_accum_ = 0.0f;
};
