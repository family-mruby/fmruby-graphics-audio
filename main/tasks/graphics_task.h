#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Graphics rendering task
 * Handles display updates and rendering
 */
void graphics_task(void *pvParameters);

/**
 * Stop the graphics task
 */
void graphics_task_stop(void);

/**
 * Tell the graphics task a canvas was presented (PUSH_CANVAS to the render
 * buffer). The task composites shortly after the last present of a burst
 * instead of on its own 33ms clock. Called by the command handler.
 */
void graphics_task_note_present(void);

#ifdef __cplusplus
}
#endif
