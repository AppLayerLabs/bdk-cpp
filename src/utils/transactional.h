#ifndef BDK_TRANSACTIONAL_H
#define BDK_TRANSACTIONAL_H

#include <concepts>
#include <functional>
#include <memory>
#include <tuple>
#include <type_traits>

namespace transactional {

template<typename T, typename Revert>
  requires std::is_nothrow_invocable_v<Revert&, T&> &&
           std::is_nothrow_move_constructible_v<Revert>
class BasicTransactional {
public:
  BasicTransactional(T& target, Revert revert)
    : target_(&target), revert_(std::move(revert)) {}

  ~BasicTransactional() noexcept { revert(); }

  BasicTransactional(const BasicTransactional&) = delete;

  BasicTransactional(BasicTransactional&& other) noexcept
    : target_(other.target_), revert_(std::move(other.revert_)) {
    other.target_ = nullptr;
  }

  BasicTransactional& operator=(const BasicTransactional&) = delete;

  BasicTransactional& operator=(BasicTransactional&& other) noexcept {
    using std::swap;
    swap(target_, other.target_);
    swap(revert_, other.revert_);
    return *this;
  }

  void commit() noexcept { target_ = nullptr; }

  void revert() noexcept {
    if (target_ == nullptr)
      return;

    std::invoke(revert_, *target_);
    target_ = nullptr;
  }

private:
  T *target_;
  Revert revert_;
};

class AnyTransactional {
public:
  template<typename T>
    requires requires (T& entry) {
      { entry.commit() } noexcept;
      { entry.revert() } noexcept;
    }
  explicit AnyTransactional(T transactional) : impl_(std::make_unique<Derived<T>>(std::move(transactional))) {}

  void commit() noexcept { impl_->commit(); }

  void revert() noexcept { impl_->revert(); }

private:
  struct Base {
    virtual ~Base() = default;
    virtual void commit() noexcept = 0;
    virtual void revert() noexcept = 0;
  };

  template<typename T>
  struct Derived : Base {
    explicit Derived(T impl) : impl_(std::move(impl)) {}
    void commit() noexcept override { impl_.commit(); }
    void revert() noexcept override { impl_.revert(); }
    T impl_;
  };

  std::unique_ptr<Base> impl_;
};

template<typename... Ts>
class Group {
public:
  constexpr Group(Ts... transactions) : transactions_(std::forward<Ts>(transactions)...) {}

  constexpr ~Group() { revert(); }

  constexpr void commit() {
    std::invoke([this] <size_t... Is> (std::index_sequence<Is...>) {
      (void) std::initializer_list<int>({(std::get<sizeof...(Ts) - Is - 1>(transactions_).commit(), 0)...});
    }, std::make_index_sequence<sizeof...(Ts)>{});
  }

  constexpr void revert() {
    std::invoke([this] <size_t... Is> (std::index_sequence<Is...>) {
      (void) std::initializer_list<int>({(std::get<sizeof...(Ts) - Is - 1>(transactions_).revert(), 0)...});
    }, std::make_index_sequence<sizeof...(Ts)>{});
  }

private:
  std::tuple<Ts...> transactions_;
};

template<typename T>
concept Checkpointable = requires (T t) { t.checkpoint(); };

auto checkpoint(auto& any) {
  return BasicTransactional(any, [any] (auto& ref) mutable noexcept(noexcept(ref = std::move(any))) {
    ref = std::move(any);
  });
}

auto checkpoint(Checkpointable auto& checkpointable) {
  return checkpointable.checkpoint();
}

auto copy(auto& target) {
  return BasicTransactional(target, [target] (auto& ref) mutable noexcept(noexcept(ref = std::move(target))) {
    ref = std::move(target);
  });
}

auto emplace(auto& container, auto&&... args) {
  auto [iterator, inserted] = container.emplace(std::forward<decltype(args)>(args)...);

  return std::make_tuple(BasicTransactional(container, [key = iterator->first, inserted] (auto& container) noexcept {
    if (inserted) {
      container.erase(key);
    }
  }), inserted);
}

auto emplaceBack(auto& container, auto&&... args) {
  container.emplace_back(std::forward<decltype(args)>(args)...);
  return BasicTransactional(container, [] (auto& container) noexcept { container.pop_back(); });
}

} // namespace transactional

#endif // BDK_TRANSACTIONAL_H
