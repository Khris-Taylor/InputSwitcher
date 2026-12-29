#pragma once

#include <obs-module.h>

#include <QChar>
#include <QLatin1String>
#include <QString>
#include <QStringView>

#include <type_traits>
#include <utility>

namespace obs_inputswitcher::i18n {

namespace detail {

inline QString toArg(const QString &value)
{
    return value;
}

inline QString toArg(QStringView value)
{
    return value.toString();
}

inline QString toArg(QLatin1String value)
{
    return QString(value);
}

inline QString toArg(const char *value)
{
    return value ? QString::fromUtf8(value) : QString();
}

inline QString toArg(QChar value)
{
    return QString(value);
}

template <typename T>
    requires(std::is_integral_v<std::decay_t<T>> &&
             !std::is_same_v<std::decay_t<T>, bool> &&
             !std::is_same_v<std::decay_t<T>, char>)
inline QString toArg(T value)
{
    return QString::number(value);
}

template <typename T>
    requires std::is_floating_point_v<std::decay_t<T>>
inline QString toArg(T value)
{
    return QString::number(value);
}

} // namespace detail

// Lookup raw UTF-8 C-string from OBS module locale table (never returns nullptr).
inline const char *cstr(const char *key) noexcept
{
    if (!key) {
        return "";
    }
    const char *resolved = obs_module_text(key);
    return resolved ? resolved : key;
}

// Lookup translated QString (UTF-8 decoded) from OBS module locale table.
// Always invoke qualified (i18n::tr(...)) so QObject::tr never shadows it.
inline QString tr(const char *key)
{
    return QString::fromUtf8(cstr(key));
}

// Safe single-pass multi-argument formatter (prevents %N substitution inside
// user-provided strings and accepts mixed QString / integral / floating args).
template <typename... Args>
    requires(sizeof...(Args) >= 1)
inline QString trFmt(const char *key, Args &&...args)
{
    return tr(key).arg(detail::toArg(std::forward<Args>(args))...);
}

// Select singular (count == 1) vs plural template for en-US / pt-BR locales.
template <typename CountT>
    requires std::is_integral_v<CountT>
inline QString trPlural(CountT count, const char *singularKey, const char *pluralKey)
{
    return tr(count == CountT{1} ? singularKey : pluralKey);
}

// Select singular vs plural template and format arguments in a single safe pass.
template <typename CountT, typename... Args>
    requires(std::is_integral_v<CountT> && sizeof...(Args) >= 1)
inline QString trPluralFmt(CountT count, const char *singularKey, const char *pluralKey, Args &&...args)
{
    return trPlural(count, singularKey, pluralKey)
        .arg(detail::toArg(std::forward<Args>(args))...);
}

} // namespace obs_inputswitcher::i18n
