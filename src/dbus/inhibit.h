#pragma once

#include <memory>

namespace sdbus {
  class IConnection;
  class IObject;
} // namespace sdbus

namespace xdpu {
  class Loop;
  class InhibitPortal {
  public:
    InhibitPortal(Loop& loop, sdbus::IConnection& connection, sdbus::IObject& object);
    ~InhibitPortal();
    InhibitPortal(const InhibitPortal&) = delete;
    InhibitPortal& operator=(const InhibitPortal&) = delete;

  private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
  };

} // namespace xdpu
