#pragma once

#include <functional>
#include <memory>
#include <utility>

namespace te::net {

template <typename CLASS, typename... ARGS>
class WeakCallback {
 public:
  WeakCallback(const std::weak_ptr<CLASS>& object,
               std::function<void(CLASS*, ARGS...)> function)
      : object_(object), function_(std::move(function)) {}

  void operator()(ARGS... args) const {
    const std::shared_ptr<CLASS> object = object_.lock();
    if (object && function_) {
      function_(object.get(), std::forward<ARGS>(args)...);
    }
  }

 private:
  std::weak_ptr<CLASS> object_;
  std::function<void(CLASS*, ARGS...)> function_;
};

template <typename CLASS, typename... ARGS>
WeakCallback<CLASS, ARGS...> MakeWeakCallback(
    const std::shared_ptr<CLASS>& object,
    void (CLASS::*function)(ARGS...)) {
  return WeakCallback<CLASS, ARGS...>(object, function);
}

template <typename CLASS, typename... ARGS>
WeakCallback<CLASS, ARGS...> MakeWeakCallback(
    const std::shared_ptr<CLASS>& object,
    void (CLASS::*function)(ARGS...) const) {
  return WeakCallback<CLASS, ARGS...>(object, function);
}

template <typename CLASS, typename... ARGS>
WeakCallback<const CLASS, ARGS...> MakeWeakCallback(
    const std::shared_ptr<const CLASS>& object,
    void (CLASS::*function)(ARGS...) const) {
  return WeakCallback<const CLASS, ARGS...>(object, function);
}

}  // namespace te::net
