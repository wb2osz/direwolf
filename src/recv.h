
/* recv.h */

void recv_init (struct audio_s *pa);

void recv_process (void);

/* For RADIOMODE TXONLY:  turn receiver on briefly before transmitting. */

int recv_listen_start (int chan);

void recv_listen_stop (int chan);