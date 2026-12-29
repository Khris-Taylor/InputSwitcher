#pragma once

#include <QByteArray>
#include <QMutex>
#include <QMutexLocker>

#include <obs.hpp>

namespace obs_inputswitcher {

class FilterClipboard {
public:
    static bool copyFromSource(obs_source_t *src)
    {
        if (!src) {
            return false;
        }
        OBSDataArrayAutoRelease arr = obs_source_backup_filters(src);
        if (!arr) {
            return false;
        }
        const size_t count = obs_data_array_count(arr);
        if (count == 0) {
            return false;
        }
        OBSDataAutoRelease root = obs_data_create();
        obs_data_set_array(root, "filters", arr);
        const char *json = obs_data_get_json(root);
        if (!json || !*json) {
            return false;
        }
        QMutexLocker lock(&mutex());
        storage() = QByteArray(json);
        cachedCount() = static_cast<int>(count);
        return true;
    }

    static bool hasFilters()
    {
        QMutexLocker lock(&mutex());
        return !storage().isEmpty();
    }

    static int filterCount()
    {
        QMutexLocker lock(&mutex());
        return cachedCount();
    }

    static bool pasteToSource(obs_source_t *dst)
    {
        if (!dst) {
            return false;
        }
        QByteArray jsonCopy;
        {
            QMutexLocker lock(&mutex());
            jsonCopy = storage();
        }
        if (jsonCopy.isEmpty()) {
            return false;
        }
        OBSDataAutoRelease root = obs_data_create_from_json(jsonCopy.constData());
        if (!root) {
            return false;
        }
        OBSDataArrayAutoRelease arr = obs_data_get_array(root, "filters");
        if (!arr || obs_data_array_count(arr) == 0) {
            return false;
        }
        obs_source_restore_filters(dst, arr);
        return true;
    }

private:
    static QMutex &mutex()
    {
        static QMutex m;
        return m;
    }

    static QByteArray &storage()
    {
        static QByteArray data;
        return data;
    }

    static int &cachedCount()
    {
        static int count = 0;
        return count;
    }
};

} // namespace obs_inputswitcher
