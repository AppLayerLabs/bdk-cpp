#ifndef BDK_SAFE_ALIAS_REGISTRY_H
#define BDK_SAFE_ALIAS_REGISTRY_H

#include <functional>
#include <cstdint>
#include <vector>

class ContractHost;
class ContractStack;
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

// From the first height
// after ContractActivation::lastLegacyHeight a host keeps map rollback state
// for its own transaction only. Maps journal the first change of each entry
// per nested frame, and a nested frame captures only the entries for which a
// mutable alias was handed out earlier in the transaction. The registry above
// is not iterated by such hosts. Defined next to the registry.
struct SafeAliasJournal {
  using Action = SafeAliasRegistry::Action;
  // Returns the current values of the map's aliased entries as a restore action.
  using FrameCapture = Action (*)(SafeBase&);

  // The host's stack when it runs at a post-legacy height, otherwise nullptr.
  static ContractStack* scoped(ContractHost& host) noexcept;
  // 0 outside nested frames; unique for each nested frame of the host.
  static uint64_t frameEpoch(const ContractStack& stack) noexcept;
  // Unique per post-legacy host transaction (never reused in the process).
  static uint64_t generation(const ContractStack& stack) noexcept;
  static void logUndo(ContractStack& stack, Action undo);
  static void noteAliased(ContractStack& stack, SafeBase& variable, FrameCapture capture);
};

#endif
