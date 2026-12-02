#ifndef PIPELINES_H
#define PIPELINES_H

/* Construção das pipelines de vídeo H.264 sobre MPEG-TS/UDP, compartilhadas
 * pelas interfaces gráficas do servidor (transmissor) e do cliente (receptor).
 *
 * Transmissor:
 *   fonte -> videoconvert -> videoscale -> videorate -> capsfilter(WxH@FPS)
 *         -> x264enc(tune=zerolatency, key-int-max=FPS) -> h264parse(config-interval=-1)
 *         -> mpegtsmux(alignment=7) -> udpsink(host:porta, sync=false)
 *
 * Receptor:
 *   udpsrc(porta, caps MPEG-TS) -> tsdemux -> h264parse -> avdec_h264
 *         -> videoconvert -> queue -> sink de vídeo (fornecido pela interface)
 *
 * Os parâmetros do codificador correspondem à "pipeline modificada", que
 * apresentou o melhor resultado na Parte 1 (ver relatorio_parte1.md). */

#include <gst/gst.h>

#define DEFAULT_VIDEO_HOST      "127.0.0.1"
#define DEFAULT_VIDEO_PORT      5000
#define DEFAULT_VIDEO_BITRATE   500     /* kbps */

/* Caps do udpsrc: UDP não transporta a descrição do formato */
#define MPEGTS_CAPS  "video/mpegts, systemstream=(boolean)true, packetsize=(int)188"

typedef enum {
  FONTE_BOLA,       /* videotestsrc pattern=ball */
  FONTE_SMPTE,      /* videotestsrc pattern=smpte */
  FONTE_CAMERA      /* autovideosrc (webcam) */
} FonteVideo;

typedef struct {
  const gchar *host;
  gint         porta;
  FonteVideo   fonte;
  gint         largura;
  gint         altura;
  gint         fps;
  gint         bitrate_kbps;
  const gchar *speed_preset;   /* nick do enum de x264enc: "ultrafast", "fast"... */
} ParametrosTransmissor;

/* Monta a pipeline do transmissor. Retorna NULL e preenche *erro em caso de
 * falha. Se udpsink_out != NULL, recebe uma referência ao udpsink (para
 * instrumentação de taxa); o chamador deve liberá-la com gst_object_unref. */
GstElement *construir_pipeline_transmissor (const ParametrosTransmissor *p,
                                            GstElement **udpsink_out,
                                            GError **erro);

/* Monta a pipeline do receptor, terminando em video_sink (a pipeline assume a
 * referência flutuante). Se udpsrc_out != NULL, recebe uma referência ao
 * udpsrc; o chamador deve liberá-la com gst_object_unref. */
GstElement *construir_pipeline_receptor (gint porta,
                                         GstElement *video_sink,
                                         GstElement **udpsrc_out,
                                         GError **erro);

/* Formata a mensagem de erro/aviso do bus como "elemento: mensagem". */
gchar *descrever_mensagem_erro (GstMessage *msg);

#endif /* PIPELINES_H */
