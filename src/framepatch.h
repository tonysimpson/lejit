/***************************************************************/
/***           Frames for CPython to read (framepatch.c)      ***/
/***************************************************************/

#ifndef _FRAMEPATCH_H
#define _FRAMEPATCH_H

/* Brings the frame of the innermost compiled call up to date with its
   locals and position from the call's record, if the frame is set up */
void update_current_frame(void);

/* Sets up and links in the frame of each compiled call on this thread that
   hasn't got one, then brings every frame up to date. The exception set,
   if any, is kept. */
void update_frames(void);

#endif /* _FRAMEPATCH_H */
