/*
 * servidor.c — Parte 2: interface gráfica do servidor de mídia (transmissor).
 *
 * Transmite vídeo H.264 em MPEG-TS sobre UDP para IP:porta configuráveis.
 * A pipeline é montada por construir_pipeline_transmissor() (pipelines.c),
 * elemento a elemento, e controlada com gst_element_set_state().
 *
 * Controles: IP/porta de destino, fonte, resolução, FPS, bitrate e
 * speed-preset do x264enc; botões Iniciar/Interromper; indicador de estado
 * com a taxa efetivamente enviada ao udpsink.
 *
 * Compilação avulsa:
 *   gcc servidor.c pipelines.c -o servidor $(pkg-config --cflags --libs gtk+-3.0 gstreamer-1.0)
 */
#include <gtk/gtk.h>
#include <gst/gst.h>

#include "pipelines.h"

typedef struct {
  /* Interface */
  GtkWidget *entrada_ip;
  GtkWidget *spin_porta;
  GtkWidget *combo_fonte;
  GtkWidget *combo_resolucao;
  GtkWidget *combo_fps;
  GtkWidget *spin_bitrate;
  GtkWidget *combo_preset;
  GtkWidget *botao_iniciar;
  GtkWidget *botao_interromper;
  GtkWidget *rotulo_estado;
  GtkWidget *rotulo_taxa;

  /* GStreamer */
  GstElement *pipeline;
  guint       bus_watch_id;
  guint       timer_taxa_id;

  /* Contadores atualizados na thread de streaming (acesso atômico) */
  gint        bytes_enviados;
  gint        buffers_enviados;
} Servidor;

static const struct { const gchar *rotulo; gint largura, altura; } RESOLUCOES[] = {
  { "320 × 240",  320,  240 },
  { "640 × 360",  640,  360 },
  { "1280 × 720", 1280, 720 },
};
static const gint FPS[] = { 15, 25, 30 };
static const gchar *PRESETS[] = { "ultrafast", "superfast", "veryfast", "faster", "fast", "medium" };

/* ------------------------------------------------------------------ */
/* Indicador de estado                                                  */
/* ------------------------------------------------------------------ */
static void
definir_estado (Servidor *s, const gchar *cor, const gchar *texto)
{
  gchar *markup = g_markup_printf_escaped (
      "<span foreground='%s' weight='bold'>●</span>  %s", cor, texto);
  gtk_label_set_markup (GTK_LABEL (s->rotulo_estado), markup);
  g_free (markup);
}

static void
habilitar_campos (Servidor *s, gboolean transmitindo)
{
  GtkWidget *campos[] = { s->entrada_ip, s->spin_porta, s->combo_fonte,
                          s->combo_resolucao, s->combo_fps, s->spin_bitrate,
                          s->combo_preset, s->botao_iniciar };
  for (gsize i = 0; i < G_N_ELEMENTS (campos); i++)
    gtk_widget_set_sensitive (campos[i], !transmitindo);
  gtk_widget_set_sensitive (s->botao_interromper, transmitindo);
}

/* Probe na entrada do udpsink: contabiliza o que de fato sai para a rede.
 * O mpegtsmux entrega lotes (GstBufferList); o udpsink envia cada buffer do
 * lote como um datagrama. Roda na thread de streaming, por isso só toca em
 * contadores atômicos. */
static GstPadProbeReturn
contar_bytes (GstPad *pad, GstPadProbeInfo *info, gpointer dados)
{
  Servidor *s = dados;

  if (info->type & GST_PAD_PROBE_TYPE_BUFFER_LIST) {
    GstBufferList *lista = GST_PAD_PROBE_INFO_BUFFER_LIST (info);
    guint n = gst_buffer_list_length (lista);
    g_atomic_int_add (&s->bytes_enviados, (gint) gst_buffer_list_calculate_size (lista));
    g_atomic_int_add (&s->buffers_enviados, (gint) n);
  } else {
    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER (info);
    g_atomic_int_add (&s->bytes_enviados, (gint) gst_buffer_get_size (buf));
    g_atomic_int_inc (&s->buffers_enviados);
  }
  return GST_PAD_PROBE_OK;
}

static gboolean
atualizar_taxa (gpointer dados)
{
  Servidor *s = dados;
  gint bytes = g_atomic_int_and (&s->bytes_enviados, 0);
  gint pacotes = g_atomic_int_and (&s->buffers_enviados, 0);
  gchar *texto = g_strdup_printf ("Enviando %.0f kbps (%d datagramas/s)",
      bytes * 8 / 1000.0, pacotes);

  gtk_label_set_text (GTK_LABEL (s->rotulo_taxa), texto);
  if (bytes == 0)
    definir_estado (s, "#c98a00", "Pipeline ativa, mas nada foi enviado no último segundo");
  else
    definir_estado (s, "#2e9e44", "Transmitindo");
  g_free (texto);
  return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------ */
/* Encerramento e liberação de recursos                                 */
/* ------------------------------------------------------------------ */
static void
liberar_pipeline (Servidor *s)
{
  if (s->timer_taxa_id) {
    g_source_remove (s->timer_taxa_id);
    s->timer_taxa_id = 0;
  }
  if (s->bus_watch_id) {
    g_source_remove (s->bus_watch_id);
    s->bus_watch_id = 0;
  }
  if (s->pipeline) {
    gst_element_set_state (s->pipeline, GST_STATE_NULL);
    gst_object_unref (s->pipeline);
    s->pipeline = NULL;
  }
}

static void
parar_pipeline (Servidor *s)
{
  liberar_pipeline (s);
  gtk_label_set_text (GTK_LABEL (s->rotulo_taxa), "");
  habilitar_campos (s, FALSE);
}

/* ------------------------------------------------------------------ */
/* Bus: tratado no loop principal do GLib (o mesmo do GTK)              */
/* ------------------------------------------------------------------ */
static gboolean
tratar_bus (GstBus *bus, GstMessage *msg, gpointer dados)
{
  Servidor *s = dados;

  switch (GST_MESSAGE_TYPE (msg)) {
    case GST_MESSAGE_ERROR: {
      gchar *texto = descrever_mensagem_erro (msg);
      gchar *estado = g_strdup_printf ("Erro — %s", texto);
      s->bus_watch_id = 0;          /* retornar FALSE remove o watch */
      parar_pipeline (s);
      definir_estado (s, "#d03030", estado);
      g_free (estado);
      g_free (texto);
      return G_SOURCE_REMOVE;
    }
    case GST_MESSAGE_WARNING:
      g_free (descrever_mensagem_erro (msg));
      break;
    case GST_MESSAGE_EOS:
      s->bus_watch_id = 0;
      parar_pipeline (s);
      definir_estado (s, "#808080", "Fim do fluxo (EOS)");
      return G_SOURCE_REMOVE;
    case GST_MESSAGE_STATE_CHANGED:
      if (GST_MESSAGE_SRC (msg) == GST_OBJECT (s->pipeline)) {
        GstState antigo, novo;
        gst_message_parse_state_changed (msg, &antigo, &novo, NULL);
        g_print ("[TX] Pipeline: %s -> %s\n",
            gst_element_state_get_name (antigo), gst_element_state_get_name (novo));
        /* PLAYING só significa que a pipeline está ativa; o indicador
         * "Transmitindo" depende de bytes chegando ao udpsink. */
        if (novo == GST_STATE_PLAYING)
          definir_estado (s, "#c98a00", "Pipeline ativa, aguardando dados...");
      }
      break;
    default:
      break;
  }
  return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------ */
/* Botões                                                               */
/* ------------------------------------------------------------------ */
static void
iniciar_transmissao (GtkButton *botao, gpointer dados)
{
  Servidor *s = dados;
  ParametrosTransmissor p;
  GstElement *udpsink = NULL;
  GstPad *pad;
  GstBus *bus;
  GError *erro = NULL;
  gint ir, ifps, ipreset;
  gchar *ip;

  /* ---- Recupera e valida os valores da interface ---- */
  ip = g_strstrip (g_strdup (gtk_entry_get_text (GTK_ENTRY (s->entrada_ip))));
  if (!g_hostname_is_ip_address (ip)) {
    definir_estado (s, "#d03030", "IP de destino inválido");
    gtk_widget_grab_focus (s->entrada_ip);
    g_free (ip);
    return;
  }
  ir      = gtk_combo_box_get_active (GTK_COMBO_BOX (s->combo_resolucao));
  ifps    = gtk_combo_box_get_active (GTK_COMBO_BOX (s->combo_fps));
  ipreset = gtk_combo_box_get_active (GTK_COMBO_BOX (s->combo_preset));

  p.host         = ip;
  p.porta        = gtk_spin_button_get_value_as_int (GTK_SPIN_BUTTON (s->spin_porta));
  p.fonte        = gtk_combo_box_get_active (GTK_COMBO_BOX (s->combo_fonte));
  p.largura      = RESOLUCOES[ir].largura;
  p.altura       = RESOLUCOES[ir].altura;
  p.fps          = FPS[ifps];
  p.bitrate_kbps = gtk_spin_button_get_value_as_int (GTK_SPIN_BUTTON (s->spin_bitrate));
  p.speed_preset = PRESETS[ipreset];

  g_print ("Iniciando transmissao: %s:%d, %dx%d@%d, %d kbps, %s\n", p.host, p.porta,
      p.largura, p.altura, p.fps, p.bitrate_kbps, p.speed_preset);

  /* ---- Configura e inicia a pipeline ---- */
  s->pipeline = construir_pipeline_transmissor (&p, &udpsink, &erro);
  g_free (ip);
  if (!s->pipeline) {
    gchar *texto = g_strdup_printf ("Erro — %s", erro->message);
    definir_estado (s, "#d03030", texto);
    g_free (texto);
    g_clear_error (&erro);
    return;
  }

  pad = gst_element_get_static_pad (udpsink, "sink");
  gst_pad_add_probe (pad, GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST,
      contar_bytes, s, NULL);
  gst_object_unref (pad);
  gst_object_unref (udpsink);
  g_atomic_int_set (&s->bytes_enviados, 0);
  g_atomic_int_set (&s->buffers_enviados, 0);

  bus = gst_element_get_bus (s->pipeline);
  s->bus_watch_id = gst_bus_add_watch (bus, tratar_bus, s);
  gst_object_unref (bus);

  habilitar_campos (s, TRUE);
  definir_estado (s, "#c98a00", "Iniciando...");

  /* Fonte live: set_state retorna sem bloquear (NO_PREROLL/ASYNC) */
  if (gst_element_set_state (s->pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
    /* A causa detalhada chega pelo bus e é exibida por tratar_bus() */
    g_printerr ("[TX] Falha ao mudar a pipeline para PLAYING.\n");
    return;
  }
  s->timer_taxa_id = g_timeout_add_seconds (1, atualizar_taxa, s);
}

static void
interromper_transmissao (GtkButton *botao, gpointer dados)
{
  Servidor *s = dados;
  g_print ("Interrompendo transmissao.\n");
  parar_pipeline (s);
  definir_estado (s, "#808080", "Parado");
}

static void
ao_fechar (GtkWidget *janela, gpointer dados)
{
  /* Os widgets já estão sendo destruídos: libera só a parte GStreamer */
  liberar_pipeline (dados);
  gtk_main_quit ();
}

/* ------------------------------------------------------------------ */
/* Construção da janela                                                 */
/* ------------------------------------------------------------------ */
static void
adicionar_linha (GtkGrid *grade, gint linha, const gchar *rotulo, GtkWidget *campo)
{
  GtkWidget *l = gtk_label_new (rotulo);
  gtk_widget_set_halign (l, GTK_ALIGN_END);
  gtk_widget_set_hexpand (campo, TRUE);
  gtk_grid_attach (grade, l, 0, linha, 1, 1);
  gtk_grid_attach (grade, campo, 1, linha, 1, 1);
}

static GtkWidget *
moldura (const gchar *titulo, GtkWidget *conteudo)
{
  GtkWidget *f = gtk_frame_new (titulo);
  gtk_container_set_border_width (GTK_CONTAINER (conteudo), 8);
  gtk_container_add (GTK_CONTAINER (f), conteudo);
  return f;
}

static GtkWidget *
nova_grade (void)
{
  GtkWidget *g = gtk_grid_new ();
  gtk_grid_set_row_spacing (GTK_GRID (g), 6);
  gtk_grid_set_column_spacing (GTK_GRID (g), 10);
  return g;
}

int
main (int argc, char *argv[])
{
  Servidor s = { 0 };
  GtkWidget *janela, *caixa, *grade_rede, *grade_qual, *botoes, *grade_estado;

  gst_init (&argc, &argv);
  gtk_init (&argc, &argv);

  janela = gtk_window_new (GTK_WINDOW_TOPLEVEL);
  gtk_window_set_title (GTK_WINDOW (janela), "Servidor Multimidia");
  gtk_window_set_default_size (GTK_WINDOW (janela), 420, 0);
  gtk_container_set_border_width (GTK_CONTAINER (janela), 12);
  g_signal_connect (janela, "destroy", G_CALLBACK (ao_fechar), &s);

  caixa = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
  gtk_container_add (GTK_CONTAINER (janela), caixa);

  /* ---- Destino ---- */
  grade_rede = nova_grade ();
  s.entrada_ip = gtk_entry_new ();
  gtk_entry_set_text (GTK_ENTRY (s.entrada_ip), DEFAULT_VIDEO_HOST);
  gtk_entry_set_placeholder_text (GTK_ENTRY (s.entrada_ip), "ex.: 192.168.0.10");
  s.spin_porta = gtk_spin_button_new_with_range (1024, 65535, 1);
  gtk_spin_button_set_value (GTK_SPIN_BUTTON (s.spin_porta), DEFAULT_VIDEO_PORT);
  adicionar_linha (GTK_GRID (grade_rede), 0, "IP de destino", s.entrada_ip);
  adicionar_linha (GTK_GRID (grade_rede), 1, "Porta UDP", s.spin_porta);
  gtk_box_pack_start (GTK_BOX (caixa), moldura ("Destino", grade_rede), FALSE, FALSE, 0);

  /* ---- Qualidade ---- */
  grade_qual = nova_grade ();
  s.combo_fonte = gtk_combo_box_text_new ();
  gtk_combo_box_text_append_text (GTK_COMBO_BOX_TEXT (s.combo_fonte), "Padrão de teste (bola)");
  gtk_combo_box_text_append_text (GTK_COMBO_BOX_TEXT (s.combo_fonte), "Barras SMPTE");
  gtk_combo_box_text_append_text (GTK_COMBO_BOX_TEXT (s.combo_fonte), "Câmera (autovideosrc)");
  gtk_combo_box_set_active (GTK_COMBO_BOX (s.combo_fonte), FONTE_BOLA);

  s.combo_resolucao = gtk_combo_box_text_new ();
  for (gsize i = 0; i < G_N_ELEMENTS (RESOLUCOES); i++)
    gtk_combo_box_text_append_text (GTK_COMBO_BOX_TEXT (s.combo_resolucao), RESOLUCOES[i].rotulo);
  gtk_combo_box_set_active (GTK_COMBO_BOX (s.combo_resolucao), 1);

  s.combo_fps = gtk_combo_box_text_new ();
  for (gsize i = 0; i < G_N_ELEMENTS (FPS); i++) {
    gchar *t = g_strdup_printf ("%d", FPS[i]);
    gtk_combo_box_text_append_text (GTK_COMBO_BOX_TEXT (s.combo_fps), t);
    g_free (t);
  }
  gtk_combo_box_set_active (GTK_COMBO_BOX (s.combo_fps), 1);

  s.spin_bitrate = gtk_spin_button_new_with_range (100, 8000, 100);
  gtk_spin_button_set_value (GTK_SPIN_BUTTON (s.spin_bitrate), DEFAULT_VIDEO_BITRATE);

  s.combo_preset = gtk_combo_box_text_new ();
  for (gsize i = 0; i < G_N_ELEMENTS (PRESETS); i++)
    gtk_combo_box_text_append_text (GTK_COMBO_BOX_TEXT (s.combo_preset), PRESETS[i]);
  gtk_combo_box_set_active (GTK_COMBO_BOX (s.combo_preset), 0);

  adicionar_linha (GTK_GRID (grade_qual), 0, "Fonte", s.combo_fonte);
  adicionar_linha (GTK_GRID (grade_qual), 1, "Resolução", s.combo_resolucao);
  adicionar_linha (GTK_GRID (grade_qual), 2, "Quadros/s", s.combo_fps);
  adicionar_linha (GTK_GRID (grade_qual), 3, "Bitrate (kbps)", s.spin_bitrate);
  adicionar_linha (GTK_GRID (grade_qual), 4, "speed-preset", s.combo_preset);
  gtk_box_pack_start (GTK_BOX (caixa), moldura ("Qualidade (H.264)", grade_qual), FALSE, FALSE, 0);

  /* ---- Botões ---- */
  botoes = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_box_set_homogeneous (GTK_BOX (botoes), TRUE);
  s.botao_iniciar = gtk_button_new_with_label ("Iniciar");
  s.botao_interromper = gtk_button_new_with_label ("Interromper");
  gtk_style_context_add_class (gtk_widget_get_style_context (s.botao_iniciar),
      GTK_STYLE_CLASS_SUGGESTED_ACTION);
  g_signal_connect (s.botao_iniciar, "clicked", G_CALLBACK (iniciar_transmissao), &s);
  g_signal_connect (s.botao_interromper, "clicked", G_CALLBACK (interromper_transmissao), &s);
  gtk_box_pack_start (GTK_BOX (botoes), s.botao_iniciar, TRUE, TRUE, 0);
  gtk_box_pack_start (GTK_BOX (botoes), s.botao_interromper, TRUE, TRUE, 0);
  gtk_box_pack_start (GTK_BOX (caixa), botoes, FALSE, FALSE, 0);

  /* ---- Estado ---- */
  grade_estado = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
  s.rotulo_estado = gtk_label_new (NULL);
  s.rotulo_taxa = gtk_label_new ("");
  gtk_label_set_line_wrap (GTK_LABEL (s.rotulo_estado), TRUE);
  gtk_widget_set_halign (s.rotulo_estado, GTK_ALIGN_START);
  gtk_widget_set_halign (s.rotulo_taxa, GTK_ALIGN_START);
  gtk_box_pack_start (GTK_BOX (grade_estado), s.rotulo_estado, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (grade_estado), s.rotulo_taxa, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (caixa), moldura ("Estado da transmissão", grade_estado), FALSE, FALSE, 0);

  habilitar_campos (&s, FALSE);
  definir_estado (&s, "#808080", "Parado");

  gtk_widget_show_all (janela);
  gtk_main ();
  return 0;
}
