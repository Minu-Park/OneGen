#pragma once

#include <stdexcept>
#include <string>

namespace onegen {

class Error : public std::runtime_error {
public:
  explicit Error(std::string m) : std::runtime_error(std::move(m)) {}
};

/** A producer refused before load by the module guard because its libraries conflict or are missing. */
class ProducerRefused : public Error {
public:
  explicit ProducerRefused(std::string m) : Error(std::move(m)) {}
};

}  // namespace onegen
