#pragma once

#include <Quotient/converters.h>

namespace Quotient {

//! \brief The value used for default-initializing a value of type \p T
//!
//! For enumerations serialized via `MetaEnum`, this is its `defaultValue` (e.g. the default
//! the Matrix specification mandates for the corresponding state event); for everything else,
//! value-initialization applies.
template <typename T>
struct DefaultValue {
    static T value() { return {}; }
};

template <typename T>
    requires Serializable_Enum<T>
struct DefaultValue<T> {
    static constexpr T value() { return MetaEnum<T>::defaultValue; }
};

namespace EventContent {
    template <typename T, const QLatin1String& KeyStr>
    struct SingleKeyValue {
        Q_IMPLICIT SingleKeyValue(const T& v = DefaultValue<T>::value()) : value(v) {}
        Q_IMPLICIT SingleKeyValue(T&& v) : value(std::move(v)) {}
        T value;
    };
} // namespace EventContent

template <typename ValueT, const QLatin1String& KeyStr>
struct JsonConverter<EventContent::SingleKeyValue<ValueT, KeyStr>> {
    using content_type = EventContent::SingleKeyValue<ValueT, KeyStr>;
    static content_type load(const QJsonValue& jv)
    {
        return fromJson<ValueT>(jv.toObject().value(JsonKey));
    }
    static QJsonObject dump(const content_type& c)
    {
        return { { JsonKey, toJson(c.value) } };
    }
    static inline const auto JsonKey = toSnakeCase(KeyStr);
};
} // namespace Quotient
