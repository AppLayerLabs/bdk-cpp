#ifndef BDK_SAFE_ALIAS_REGISTRY_H
#define BDK_SAFE_ALIAS_REGISTRY_H

#include <functional>
#include <cstdint>
#include <vector>

class DynamicContract;
class ExecutionContext;
class SafeBase;

// Raw references and iterators have no release notification. Keep their map
// registered until it is destroyed or an assignment invalidates its aliases.
class SafeAliasRegistry {
  public:
    enum class Boundary { Root, Frame };
    using Action = std::function<void()>;
    using Capture = Action (*)(SafeBase&, Boundary);
    using HeightCapture = Action (*)(SafeBase&, int64_t height, Boundary);

    struct Snapshot {
      SafeBase* variable;
      Action apply;
    };

    static bool contains(const SafeBase& variable);
    // A retained stack slot may outlive a provisional owner. Compare identity
    // without dereferencing the slot, including after allocator address reuse.
    static uint64_t token(const SafeBase* variable) noexcept;
    static bool matches(const SafeBase* variable, uint64_t token) noexcept;
    // Ordinary enrollment is needed only until its host completes. An
    // exposed mutable alias can outlive that host and remains persistent.
    static void remember(SafeBase& variable, DynamicContract* owner, Capture capture,
                         bool persistent = true);
    static void rememberWithHeight(SafeBase& variable, DynamicContract* owner,
                                   HeightCapture capture, bool persistent = true);
    static void demote(const SafeBase& variable) noexcept;
    static void forgetTransient(const SafeBase& variable) noexcept;
    static void forget(const SafeBase& variable) noexcept;
    static std::vector<Snapshot> snapshot(const ExecutionContext& context, Boundary boundary);
};

#endif
