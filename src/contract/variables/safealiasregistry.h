#ifndef BDK_SAFE_ALIAS_REGISTRY_H
#define BDK_SAFE_ALIAS_REGISTRY_H

#include <functional>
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

    struct Snapshot {
      SafeBase* variable;
      Action apply;
    };

    static bool contains(const SafeBase& variable);
    static void remember(SafeBase& variable, DynamicContract* owner, Capture capture);
    static void forget(const SafeBase& variable) noexcept;
    static std::vector<Snapshot> snapshot(const ExecutionContext& context, Boundary boundary);
};

#endif
