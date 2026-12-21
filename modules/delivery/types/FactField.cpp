#include "delivery/types/FactField.h"

namespace pp::delivery {

bool IsNewer(const std::optional<FactField>& held, const FactField& arrived) {
  if (!held) {
    return true;
  }
  if (arrived.version != held->version) {
    return arrived.version > held->version;
  }
  return arrived.state > held->state;
}

bool KeepNewer(std::optional<FactField>& held, const FactField& arrived) {
  if (!IsNewer(held, arrived)) {
    return false;
  }
  held = arrived;
  return true;
}

FactField NextFactField(const std::optional<FactField>& held, std::string state) {
  return FactField{.state = std::move(state), .version = (held ? held->version : 0) + 1};
}

common::Object FactFieldToJson(const FactField& field) {
  common::Object json;
  json.set("state", field.state);
  json.set("version", field.version);
  return json;
}

Roe<FactField> FactFieldFromJson(const common::Object& json) {
  FactField field;
  field.state = json.getString("state").value_or("");
  field.version = json.getIf<int64_t>("version").value_or(0);
  if (field.state.empty() || field.version < 1) {
    return Error("fact field: no state or version");
  }
  return field;
}

} // namespace pp::delivery
