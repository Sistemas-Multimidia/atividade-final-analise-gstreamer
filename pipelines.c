/*
 * pipelines.c — construção das pipelines H.264 / MPEG-TS / UDP usadas pelo
 * servidor e pelo cliente gráficos. Ver pipelines.h.
 */
#include "pipelines.h"

/* Tempo sem pacotes até o udpsrc emitir a mensagem "GstUDPSrcTimeout" */
#define UDP_TIMEOUT_NS  (3 * GST_SECOND)

/* Cria um elemento ou registra no GError qual plugin está faltando */
static GstElement *
criar (const gchar *fabrica, const gchar *nome, GError **erro)
{
  GstElement *e = gst_element_factory_make (fabrica, nome);
  if (!e && erro && !*erro)
    g_set_error (erro, GST_CORE_ERROR, GST_CORE_ERROR_MISSING_PLUGIN,
        "Elemento '%s' indisponível (plugin GStreamer não instalado?)", fabrica);
  return e;
}

static void
liberar_nao_usados (GstElement **v, gsize n)
{
  for (gsize i = 0; i < n; i++)
    if (v[i])
      gst_object_unref (gst_object_ref_sink (v[i]));
}

/* ------------------------------------------------------------------ */
/* Transmissor                                                          */
/* ------------------------------------------------------------------ */
GstElement *
construir_pipeline_transmissor (const ParametrosTransmissor *p,
                                GstElement **udpsink_out,
                                GError **erro)
{
  GstElement *pipeline, *fonte, *convert, *scale, *rate, *filtro;
  GstElement *encoder, *parser, *mux, *sink;
  GstCaps *caps;

  if (p->fonte == FONTE_CAMERA)
    fonte = criar ("autovideosrc", "fonte", erro);
  else
    fonte = criar ("videotestsrc", "fonte", erro);
  convert = criar ("videoconvert", "tx_convert", erro);
  /* videoscale/videorate adaptam qualquer fonte (ex.: webcam) aos caps pedidos */
  scale   = criar ("videoscale",   "tx_scale",   erro);
  rate    = criar ("videorate",    "tx_rate",    erro);
  filtro  = criar ("capsfilter",   "tx_caps",    erro);
  encoder = criar ("x264enc",      "encoder",    erro);
  parser  = criar ("h264parse",    "tx_parser",  erro);
  mux     = criar ("mpegtsmux",    "mux",        erro);
  sink    = criar ("udpsink",      "udp_sink",   erro);
  pipeline = gst_pipeline_new ("transmissor-video");

  if (!fonte || !convert || !scale || !rate || !filtro || !encoder ||
      !parser || !mux || !sink) {
    GstElement *todos[] = { fonte, convert, scale, rate, filtro, encoder,
                            parser, mux, sink, pipeline };
    liberar_nao_usados (todos, G_N_ELEMENTS (todos));
    return NULL;
  }

  if (p->fonte != FONTE_CAMERA) {
    g_object_set (fonte, "is-live", TRUE, NULL);
    gst_util_set_object_arg (G_OBJECT (fonte), "pattern",
        p->fonte == FONTE_SMPTE ? "smpte" : "ball");
  }

  caps = gst_caps_new_simple ("video/x-raw",
      "width",     G_TYPE_INT,        p->largura,
      "height",    G_TYPE_INT,        p->altura,
      "framerate", GST_TYPE_FRACTION, p->fps, 1,
      NULL);
  g_object_set (filtro, "caps", caps, NULL);
  gst_caps_unref (caps);

  /* zerolatency: sem B-frames nem lookahead, cada quadro sai imediatamente.
   * key-int-max = FPS: um quadro-chave por segundo, para que um receptor que
   * entre no meio do fluxo comece a decodificar em no máximo ~1 s. */
  g_object_set (encoder,
      "bitrate",     (guint) p->bitrate_kbps,
      "key-int-max", (guint) p->fps,
      NULL);
  gst_util_set_object_arg (G_OBJECT (encoder), "tune", "zerolatency");
  gst_util_set_object_arg (G_OBJECT (encoder), "speed-preset", p->speed_preset);

  /* Reenvia SPS/PPS antes de cada quadro-chave: sem eles o decodificador
   * não consegue iniciar a decodificação. */
  g_object_set (parser, "config-interval", -1, NULL);
  /* 7 pacotes TS de 188 bytes = 1316 bytes por datagrama UDP (cabe na MTU) */
  g_object_set (mux, "alignment", 7, NULL);
  /* Fonte já é live: sincronizar novamente no udpsink só acrescenta atraso */
  g_object_set (sink, "host", p->host, "port", p->porta, "sync", FALSE, NULL);

  gst_bin_add_many (GST_BIN (pipeline), fonte, convert, scale, rate, filtro,
      encoder, parser, mux, sink, NULL);
  if (!gst_element_link_many (fonte, convert, scale, rate, filtro, encoder,
          parser, mux, sink, NULL)) {
    g_set_error (erro, GST_CORE_ERROR, GST_CORE_ERROR_NEGOTIATION,
        "Não foi possível conectar os elementos do transmissor");
    gst_object_unref (pipeline);
    return NULL;
  }

  if (udpsink_out)
    *udpsink_out = gst_object_ref (sink);
  return pipeline;
}

/* ------------------------------------------------------------------ */
/* Receptor                                                             */
/* ------------------------------------------------------------------ */

/* O tsdemux só cria o pad de vídeo depois de ler a tabela PMT do fluxo */
static void
tsdemux_pad_added (GstElement *demux, GstPad *novo_pad, gpointer parser)
{
  GstPad *sink_pad = gst_element_get_static_pad (GST_ELEMENT (parser), "sink");
  GstCaps *caps = gst_pad_get_current_caps (novo_pad);
  const gchar *tipo;

  if (!caps)
    caps = gst_pad_query_caps (novo_pad, NULL);
  tipo = gst_structure_get_name (gst_caps_get_structure (caps, 0));

  if (g_str_has_prefix (tipo, "video/x-h264") && !gst_pad_is_linked (sink_pad)) {
    if (GST_PAD_LINK_FAILED (gst_pad_link (novo_pad, sink_pad)))
      g_printerr ("[RX] Falha ao conectar o pad '%s' do tsdemux.\n", tipo);
  } else {
    g_print ("[RX] Pad '%s' do tsdemux ignorado.\n", tipo);
  }

  gst_caps_unref (caps);
  gst_object_unref (sink_pad);
}

GstElement *
construir_pipeline_receptor (gint porta,
                             GstElement *video_sink,
                             GstElement **udpsrc_out,
                             GError **erro)
{
  GstElement *pipeline, *src, *demux, *parser, *decoder, *convert, *queue;
  GstCaps *caps;

  src     = criar ("udpsrc",       "udp_src",    erro);
  demux   = criar ("tsdemux",      "demux",      erro);
  parser  = criar ("h264parse",    "rx_parser",  erro);
  decoder = criar ("avdec_h264",   "decoder",    erro);
  convert = criar ("videoconvert", "rx_convert", erro);
  /* Desacopla a decodificação da thread de renderização */
  queue   = criar ("queue",        "rx_queue",   erro);
  pipeline = gst_pipeline_new ("receptor-video");

  if (!src || !demux || !parser || !decoder || !convert || !queue || !video_sink) {
    GstElement *todos[] = { src, demux, parser, decoder, convert, queue,
                            video_sink, pipeline };
    if (!video_sink && erro && !*erro)
      g_set_error (erro, GST_CORE_ERROR, GST_CORE_ERROR_MISSING_PLUGIN,
          "Nenhum sink de vídeo disponível");
    liberar_nao_usados (todos, G_N_ELEMENTS (todos));
    return NULL;
  }

  caps = gst_caps_from_string (MPEGTS_CAPS);
  g_object_set (src,
      "port",    porta,
      "caps",    caps,
      "timeout", (guint64) UDP_TIMEOUT_NS,
      NULL);
  gst_caps_unref (caps);

  gst_bin_add_many (GST_BIN (pipeline), src, demux, parser, decoder, convert,
      queue, video_sink, NULL);

  if (!gst_element_link (src, demux) ||
      !gst_element_link_many (parser, decoder, convert, queue, video_sink, NULL)) {
    g_set_error (erro, GST_CORE_ERROR, GST_CORE_ERROR_NEGOTIATION,
        "Não foi possível conectar os elementos do receptor");
    gst_object_unref (pipeline);
    return NULL;
  }
  g_signal_connect (demux, "pad-added", G_CALLBACK (tsdemux_pad_added), parser);

  if (udpsrc_out)
    *udpsrc_out = gst_object_ref (src);
  return pipeline;
}

/* ------------------------------------------------------------------ */
gchar *
descrever_mensagem_erro (GstMessage *msg)
{
  GError *err = NULL;
  gchar *dbg = NULL, *texto;

  if (GST_MESSAGE_TYPE (msg) == GST_MESSAGE_WARNING)
    gst_message_parse_warning (msg, &err, &dbg);
  else
    gst_message_parse_error (msg, &err, &dbg);

  texto = g_strdup_printf ("%s: %s", GST_OBJECT_NAME (msg->src), err->message);
  g_printerr ("[GST] %s\n[GST] Debug: %s\n", texto, dbg ? dbg : "nenhum");
  g_clear_error (&err);
  g_free (dbg);
  return texto;
}
