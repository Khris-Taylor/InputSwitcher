#pragma once

#include <obs.h>

namespace obs_inputswitcher::compat {

/**
 * Wrappers for sceneitem transform/bounds APIs introduced after OBS 30.0
 * (obs_sceneitem_*_info2 and obs_sceneitem_*_bounds_crop arrived in OBS 30.1/31).
 */
inline bool sceneItemGetBoundsCrop(const obs_sceneitem_t *item)
{
#if defined(LIBOBS_API_MAJOR_VER) && LIBOBS_API_MAJOR_VER >= 31
    return obs_sceneitem_get_bounds_crop(item);
#else
    (void)item;
    return false;
#endif
}

inline void sceneItemSetBoundsCrop(obs_sceneitem_t *item, bool crop)
{
#if defined(LIBOBS_API_MAJOR_VER) && LIBOBS_API_MAJOR_VER >= 31
    obs_sceneitem_set_bounds_crop(item, crop);
#else
    (void)item;
    (void)crop;
#endif
}

inline void sceneItemGetInfo(const obs_sceneitem_t *item, struct obs_transform_info *info)
{
#if defined(LIBOBS_API_MAJOR_VER) && LIBOBS_API_MAJOR_VER >= 31
    obs_sceneitem_get_info2(item, info);
#else
    obs_sceneitem_get_info(item, info);
#endif
}

inline void sceneItemSetInfo(obs_sceneitem_t *item, const struct obs_transform_info *info)
{
#if defined(LIBOBS_API_MAJOR_VER) && LIBOBS_API_MAJOR_VER >= 31
    obs_sceneitem_set_info2(item, info);
#else
    obs_sceneitem_set_info(item, info);
#endif
}

inline bool transformCropToBounds(const struct obs_transform_info &info)
{
#if defined(LIBOBS_API_MAJOR_VER) && LIBOBS_API_MAJOR_VER >= 31
    return info.crop_to_bounds;
#else
    (void)info;
    return false;
#endif
}

inline void setTransformCropToBounds(struct obs_transform_info &info, bool crop)
{
#if defined(LIBOBS_API_MAJOR_VER) && LIBOBS_API_MAJOR_VER >= 31
    info.crop_to_bounds = crop;
#else
    (void)info;
    (void)crop;
#endif
}

inline void resetAudioMonitoring()
{
#if defined(LIBOBS_API_MAJOR_VER) && LIBOBS_API_MAJOR_VER >= 31
    obs_reset_audio_monitoring();
#endif
}

} // namespace obs_inputswitcher::compat
