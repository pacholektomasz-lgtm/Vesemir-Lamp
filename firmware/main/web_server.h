#pragma once

// HTTP UI + REST endpoints on esp_http_server.
//
//  GET  /            index.html (SPIFFS /spiffs/index.html, fallback: copy embedded in firmware)
//  GET  /state       JSON state
//  POST /setmode /preset /toggleled /saveled          (LED control, no auth)
//  GET  /ota, POST /update /uploadindex                (admin: HTTP Basic auth)
//  POST /savewifi /savemqtt /savesettings              (admin: HTTP Basic auth)
//
// Forms are accepted both as application/x-www-form-urlencoded and as
// multipart/form-data; uploads both as raw body and as multipart.

namespace web_server {

void start();

}  // namespace web_server
