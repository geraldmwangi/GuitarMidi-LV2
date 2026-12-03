#include <lv2logger.hpp>

LV2Logger::LV2Logger(LV2_URID_Map *map, LV2_Log_Log *log)
{
    lv2_log_logger_init(&m_logger, map, log);
}

void LV2Logger::info(const char *info_message, va_list args)
{
    lv2_log_vprintf(&m_logger, m_logger.Note, info_message, args);
}

void LV2Logger::error(const char *error_message, va_list args)
{
    lv2_log_vprintf(&m_logger, m_logger.Error, error_message, args);
}

void LV2Logger::warn(const char *warn_message, va_list args)
{
    lv2_log_vprintf(&m_logger, m_logger.Warning, warn_message, args);
}
