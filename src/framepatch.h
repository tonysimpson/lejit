/***************************************************************/
/***           Frames for CPython to read (framepatch.c)      ***/
/***************************************************************/

#ifndef _FRAMEPATCH_H
#define _FRAMEPATCH_H

/* Brings the frame of the innermost compiled run up to date from the
   record of its call: its locals and position */
void update_current_frame(void);

#endif /* _FRAMEPATCH_H */
