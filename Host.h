/** \file
	\brief Access to tSIP host log (plugin interface v2), implemented in main.cpp
*/
#ifndef HostH
#define HostH

/** \brief Log to tSIP log (printf-like), adds "MQTT: " prefix and newline; any thread */
void HostLog(const char *fmt, ...);

#endif
