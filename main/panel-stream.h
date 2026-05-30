#ifndef __PANEL_STREAM_H__
#define __PANEL_STREAM_H__

#ifdef __cplusplus
extern "C" {
#endif /* __cplusplus */

// Push the live-stream panel. It registers as the FSP (BLE) message
// endpoint and displays pal8 frames pushed from a Web Bluetooth client,
// double-buffered in RAM. See web-uploads/ for the companion webapp.
int pushPanelStream(void);

#ifdef __cplusplus
}
#endif /* __cplusplus */

#endif /* __PANEL_STREAM_H__ */
