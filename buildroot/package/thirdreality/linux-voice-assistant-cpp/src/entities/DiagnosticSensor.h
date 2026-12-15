#pragma once

#include <optional>
#include <utility>

#include "entities/Entity.h"
#include "protocol/MessageRegistry.h"
#include "api.pb.h"

namespace lva::entities {

// Polled by the API loop. A new subscriber gets its own snapshot even if
// another connection already received the most recent change.
class DiagnosticSensor final : public Entity {
   public:
    using Getter = std::function<std::optional<float>()>;

    DiagnosticSensor(std::uint32_t key, const char* id, const char* name,
                     const char* unit, int decimals, Getter getter)
        : Entity(key, id, name), unit_(unit), decimals_(decimals), getter_(std::move(getter)) {}

    void OnListEntities(const ResponseSink& sink) override {
        ::ListEntitiesSensorResponse info;
        info.set_key(key());
        info.set_object_id(object_id());
        info.set_name(name());
        info.set_unit_of_measurement(unit_);
        info.set_accuracy_decimals(decimals_);
        info.set_entity_category(::ENTITY_CATEGORY_DIAGNOSTIC);
        info.set_disabled_by_default(true);
        sink(proto::kIdListEntitiesSensorResponse, info);
    }

    void OnSubscribeStates(const ResponseSink& sink) override {
        Publish(sink, getter_());
    }

    void Poll(const ResponseSink& sink) {
        const auto current = getter_();
        if (current == last_) return;
        last_ = current;
        Publish(sink, current);
    }

   private:
    void Publish(const ResponseSink& sink, std::optional<float> value) const {
        ::SensorStateResponse response;
        response.set_key(key());
        if (value) response.set_state(*value);
        else response.set_missing_state(true);
        sink(proto::kIdSensorStateResponse, response);
    }

    std::string unit_;
    int decimals_;
    Getter getter_;
    std::optional<float> last_;
};

}  // namespace lva::entities
