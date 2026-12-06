#pragma once

namespace rovervision {

int listDevices();
int broadcast(const char* device, const char* size, const char* format, const char* audioDevice = nullptr);
int preview(const char* device, const char* size = nullptr, const char* format = nullptr);

}  // namespace rovervision
