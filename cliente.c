/*
 * cliente.c — Parte 2: interface gráfica do cliente de mídia (receptor).
 *
 * Recebe vídeo H.264 em MPEG-TS sobre UDP na porta configurada. A pipeline é
 * montada por construir_pipeline_receptor() (pipelines.c).
 *
 * Reprodução:
 *   - embutida na janela do cliente, usando o widget fornecido pelo gtksink
 *     (desafio adicional); ou
 *   - em janela separada, com autovideosink (opção desmarcada ou gtksink
 *     indisponível).
 *
 * O indicador de estado não confia no estado PLAYING: ele distingue
 * "aguardando pacotes", "pacotes chegando mas nenhum quadro decodificado"
 * (ex.: esperando quadro-chave/SPS-PPS) e "recebendo vídeo", contando pacotes
 * no udpsrc e quadros decodificados antes do sink.
 *
 * Compilação avulsa:
 *   gcc cliente.c pipelines.c -o cliente $(pkg-config --cflags --libs gtk+-3.0 gstreamer-1.0)
 */
#include <gtk/gtk.h>
#include <gst/gst.h>

#include "pipelines.h"

typedef struct {
  /* Interface */
  GtkWidget *spin_porta;
  GtkWidget *check_embutido;
  GtkWidget *botao_iniciar;
  GtkWidget *botao_interromper;
  GtkWidget *rotulo_estado;
  GtkWidget *rotulo_detalhes;
  GtkWidget *area_video;       /* contêiner do widget do gtksink */
  GtkWidget *widget_video;     /* widget do gtksink, quando embutido */
  GtkWidget *aviso_sem_video;

  /* GStreamer */
  GstElement *pipeline;
  GstPad     *pad_quadros;     /* saída da queue, antes do sink */
  guint       bus_watch_id;
  guint       timer_id;
  gint        porta;
  gboolean    ja_recebeu;      /* algum pacote já chegou nesta sessão */

  /* Contadores atualizados nas threads de streaming (acesso atômico) */
  gint        pacotes;
  gint        bytes;
  gint        quadros;
} Cliente;

/* ------------------------------------------------------------------ */
/* Indicador de estado                                                  */
/* ------------------------------------------------------------------ */
static void
definir_estado (Cliente *c, const gchar *cor, const gchar *texto)
{
  gchar *markup = g_markup_printf_escaped (
      "<span foreground='%s' weight='bold'>●</span>  %s", cor, texto);
  gtk_label_set_markup (GTK_LABEL (c->rotulo_estado), markup);
  g_free (markup);
}

static void
habilitar_campos (Cliente *c, gboolean recebendo)
{
  gtk_widget_set_sensitive (c->spin_porta, !recebendo);
  gtk_widget_set_sensitive (c->check_embutido, !recebendo);
  gtk_widget_set_sensitive (c->botao_iniciar, !recebendo);
  gtk_widget_set_sensitive (c->botao_interromper, recebendo);
}

static GstPadProbeReturn
contar_pacotes (GstPad *pad, GstPadProbeInfo *info, gpointer dados)
{
  Cliente *c = dados;
  g_atomic_int_inc (&c->pacotes);
  g_atomic_int_add (&c->bytes, (gint) gst_buffer_get_size (GST_PAD_PROBE_INFO_BUFFER (info)));
  return GST_PAD_PROBE_OK;
}

static GstPadProbeReturn
contar_quadros (GstPad *pad, GstPadProbeInfo *info, gpointer dados)
{
  Cliente *c = dados;
  g_atomic_int_inc (&c->quadros);
  return GST_PAD_PROBE_OK;
}

/* Executado a cada segundo no loop principal: classifica a recepção */
static gboolean
atualizar_estado (gpointer dados)
{
  Cliente *c = dados;
  gint pacotes = g_atomic_int_and (&c->pacotes, 0);
  gint bytes   = g_atomic_int_and (&c->bytes, 0);
  gint quadros = g_atomic_int_and (&c->quadros, 0);
  gchar *texto;

  if (pacotes > 0)
    c->ja_recebeu = TRUE;

  if (quadros > 0) {
    GstCaps *caps = gst_pad_get_current_caps (c->pad_quadros);
    gint w = 0, h = 0;
    if (caps) {
      GstStructure *st = gst_caps_get_structure (caps, 0);
      gst_structure_get_int (st, "width", &w);
      gst_structure_get_int (st, "height", &h);
      gst_caps_unref (caps);
    }
    definir_estado (c, "#2e9e44", "Recebendo vídeo");
    texto = g_strdup_printf ("%d × %d — %d quadros/s — %.0f kbps", w, h, quadros,
        bytes * 8 / 1000.0);
  } else if (pacotes > 0) {
    definir_estado (c, "#c98a00",
        "Pacotes chegando, mas nenhum quadro decodificado (aguardando quadro-chave?)");
    texto = g_strdup_printf ("%d pacotes/s — %.0f kbps", pacotes, bytes * 8 / 1000.0);
  } else if (c->ja_recebeu) {
    definir_estado (c, "#d03030", "Fluxo interrompido: nenhum pacote no último segundo");
    texto = g_strdup ("");
  } else {
    definir_estado (c, "#c98a00", "Aguardando pacotes... (o transmissor está ativo?)");
    texto = g_strdup_printf ("Escutando UDP na porta %d", c->porta);
  }

  gtk_label_set_text (GTK_LABEL (c->rotulo_detalhes), texto);
  g_free (texto);
  return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------ */
/* Encerramento e liberação de recursos                                 */
/* ------------------------------------------------------------------ */
static void
liberar_pipeline (Cliente *c)
{
  if (c->timer_id) {
    g_source_remove (c->timer_id);
    c->timer_id = 0;
  }
  if (c->bus_watch_id) {
    g_source_remove (c->bus_watch_id);
    c->bus_watch_id = 0;
  }
  if (c->pipeline) {
    gst_element_set_state (c->pipeline, GST_STATE_NULL);
    gst_object_unref (c->pipeline);
    c->pipeline = NULL;
  }
  g_clear_object (&c->pad_quadros);
}

static void
parar_pipeline (Cliente *c)
{
  liberar_pipeline (c);
  if (c->widget_video) {
    gtk_container_remove (GTK_CONTAINER (c->area_video), c->widget_video);
    c->widget_video = NULL;
  }
  gtk_label_set_text (GTK_LABEL (c->aviso_sem_video), "Sem vídeo");
  gtk_widget_show (c->aviso_sem_video);
  gtk_label_set_text (GTK_LABEL (c->rotulo_detalhes), "");
  habilitar_campos (c, FALSE);
}

/* ------------------------------------------------------------------ */
/* Bus: tratado no loop principal do GLib (o mesmo do GTK)              */
/* ------------------------------------------------------------------ */
static gboolean
tratar_bus (GstBus *bus, GstMessage *msg, gpointer dados)
{
  Cliente *c = dados;

  switch (GST_MESSAGE_TYPE (msg)) {
    case GST_MESSAGE_ERROR: {
      gchar *texto = descrever_mensagem_erro (msg);
      gchar *estado = g_strdup_printf ("Erro — %s", texto);
      c->bus_watch_id = 0;          /* retornar FALSE remove o watch */
      parar_pipeline (c);
      definir_estado (c, "#d03030", estado);
      g_free (estado);
      g_free (texto);
      return G_SOURCE_REMOVE;
    }
    case GST_MESSAGE_WARNING:
      g_free (descrever_mensagem_erro (msg));
      break;
    case GST_MESSAGE_EOS:
      c->bus_watch_id = 0;
      parar_pipeline (c);
      definir_estado (c, "#808080", "Fim do fluxo (EOS)");
      return G_SOURCE_REMOVE;
    case GST_MESSAGE_STATE_CHANGED:
      if (GST_MESSAGE_SRC (msg) == GST_OBJECT (c->pipeline)) {
        GstState antigo, novo;
        gst_message_parse_state_changed (msg, &antigo, &novo, NULL);
        g_print ("[RX] Pipeline: %s -> %s\n",
            gst_element_state_get_name (antigo), gst_element_state_get_name (novo));
      }
      break;
    case GST_MESSAGE_ELEMENT:
      if (gst_message_has_name (msg, "GstUDPSrcTimeout"))
        g_print ("[RX] udpsrc: nenhum pacote nos últimos segundos.\n");
      break;
    default:
      break;
  }
  return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------ */
/* Botões                                                               */
/* ------------------------------------------------------------------ */
static GstElement *
criar_sink_video (Cliente *c)
{
  GstElement *sink = NULL;

  if (gtk_toggle_button_get_active (GTK_TOGGLE_BUTTON (c->check_embutido))) {
    sink = gst_element_factory_make ("gtksink", "video_sink");
    if (sink) {
      /* O widget precisa ser obtido na thread da interface (aqui) */
      g_object_get (sink, "widget", &c->widget_video, NULL);
      gtk_widget_hide (c->aviso_sem_video);
      gtk_box_pack_start (GTK_BOX (c->area_video), c->widget_video, TRUE, TRUE, 0);
      gtk_widget_show (c->widget_video);
      g_object_unref (c->widget_video);   /* a área de vídeo mantém a referência */
      return sink;
    }
    g_printerr ("[RX] gtksink indisponível; usando janela separada.\n");
  }
  sink = gst_element_factory_make ("autovideosink", "video_sink");
  gtk_label_set_text (GTK_LABEL (c->aviso_sem_video), "Vídeo exibido em janela separada");
  return sink;
}

static void
iniciar_recepcao (GtkButton *botao, gpointer dados)
{
  Cliente *c = dados;
  GstElement *udpsrc = NULL, *queue, *sink;
  GstPad *pad;
  GstBus *bus;
  GError *erro = NULL;

  c->porta = gtk_spin_button_get_value_as_int (GTK_SPIN_BUTTON (c->spin_porta));
  g_print ("Iniciando recepcao na porta %d\n", c->porta);

  sink = criar_sink_video (c);
  c->pipeline = construir_pipeline_receptor (c->porta, sink, &udpsrc, &erro);
  if (!c->pipeline) {
    gchar *texto = g_strdup_printf ("Erro — %s", erro->message);
    parar_pipeline (c);
    definir_estado (c, "#d03030", texto);
    g_free (texto);
    g_clear_error (&erro);
    return;
  }

  pad = gst_element_get_static_pad (udpsrc, "src");
  gst_pad_add_probe (pad, GST_PAD_PROBE_TYPE_BUFFER, contar_pacotes, c, NULL);
  gst_object_unref (pad);
  gst_object_unref (udpsrc);

  queue = gst_bin_get_by_name (GST_BIN (c->pipeline), "rx_queue");
  c->pad_quadros = gst_element_get_static_pad (queue, "src");
  gst_pad_add_probe (c->pad_quadros, GST_PAD_PROBE_TYPE_BUFFER, contar_quadros, c, NULL);
  gst_object_unref (queue);

  g_atomic_int_set (&c->pacotes, 0);
  g_atomic_int_set (&c->bytes, 0);
  g_atomic_int_set (&c->quadros, 0);
  c->ja_recebeu = FALSE;

  bus = gst_element_get_bus (c->pipeline);
  c->bus_watch_id = gst_bus_add_watch (bus, tratar_bus, c);
  gst_object_unref (bus);

  habilitar_campos (c, TRUE);

  /* Falha aqui normalmente indica porta em uso; a causa chega pelo bus */
  if (gst_element_set_state (c->pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
    g_printerr ("[RX] Falha ao mudar a pipeline para PLAYING (porta %d em uso?).\n", c->porta);
    return;
  }

  /* PLAYING não garante vídeo: o estado real vem dos contadores */
  definir_estado (c, "#c98a00", "Aguardando pacotes...");
  c->timer_id = g_timeout_add_seconds (1, atualizar_estado, c);
}

static void
interromper_recepcao (GtkButton *botao, gpointer dados)
{
  Cliente *c = dados;
  g_print ("Interrompendo recepcao.\n");
  parar_pipeline (c);
  definir_estado (c, "#808080", "Parado");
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
int
main (int argc, char *argv[])
{
  Cliente c = { 0 };
  GtkWidget *janela, *raiz, *painel, *grade, *botoes, *estado, *moldura;
  GtkWidget *rotulo_porta;
  GtkCssProvider *css;

  gst_init (&argc, &argv);
  gtk_init (&argc, &argv);

  janela = gtk_window_new (GTK_WINDOW_TOPLEVEL);
  gtk_window_set_title (GTK_WINDOW (janela), "Cliente Multimidia");
  gtk_window_set_default_size (GTK_WINDOW (janela), 960, 480);
  gtk_container_set_border_width (GTK_CONTAINER (janela), 12);
  g_signal_connect (janela, "destroy", G_CALLBACK (ao_fechar), &c);

  raiz = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 12);
  gtk_container_add (GTK_CONTAINER (janela), raiz);

  /* ---- Painel de controles (esquerda) ---- */
  painel = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_set_size_request (painel, 280, -1);
  gtk_box_pack_start (GTK_BOX (raiz), painel, FALSE, FALSE, 0);

  grade = gtk_grid_new ();
  gtk_grid_set_row_spacing (GTK_GRID (grade), 6);
  gtk_grid_set_column_spacing (GTK_GRID (grade), 10);
  gtk_container_set_border_width (GTK_CONTAINER (grade), 8);
  rotulo_porta = gtk_label_new ("Porta UDP");
  gtk_widget_set_halign (rotulo_porta, GTK_ALIGN_END);
  c.spin_porta = gtk_spin_button_new_with_range (1024, 65535, 1);
  gtk_spin_button_set_value (GTK_SPIN_BUTTON (c.spin_porta), DEFAULT_VIDEO_PORT);
  gtk_widget_set_hexpand (c.spin_porta, TRUE);
  c.check_embutido = gtk_check_button_new_with_label ("Exibir vídeo nesta janela (gtksink)");
  gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (c.check_embutido), TRUE);
  gtk_grid_attach (GTK_GRID (grade), rotulo_porta, 0, 0, 1, 1);
  gtk_grid_attach (GTK_GRID (grade), c.spin_porta, 1, 0, 1, 1);
  gtk_grid_attach (GTK_GRID (grade), c.check_embutido, 0, 1, 2, 1);
  moldura = gtk_frame_new ("Recepção");
  gtk_container_add (GTK_CONTAINER (moldura), grade);
  gtk_box_pack_start (GTK_BOX (painel), moldura, FALSE, FALSE, 0);

  botoes = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_box_set_homogeneous (GTK_BOX (botoes), TRUE);
  c.botao_iniciar = gtk_button_new_with_label ("Iniciar");
  c.botao_interromper = gtk_button_new_with_label ("Interromper");
  gtk_style_context_add_class (gtk_widget_get_style_context (c.botao_iniciar),
      GTK_STYLE_CLASS_SUGGESTED_ACTION);
  g_signal_connect (c.botao_iniciar, "clicked", G_CALLBACK (iniciar_recepcao), &c);
  g_signal_connect (c.botao_interromper, "clicked", G_CALLBACK (interromper_recepcao), &c);
  gtk_box_pack_start (GTK_BOX (botoes), c.botao_iniciar, TRUE, TRUE, 0);
  gtk_box_pack_start (GTK_BOX (botoes), c.botao_interromper, TRUE, TRUE, 0);
  gtk_box_pack_start (GTK_BOX (painel), botoes, FALSE, FALSE, 0);

  estado = gtk_box_new (GTK_ORIENTATION_VERTICAL, 4);
  gtk_container_set_border_width (GTK_CONTAINER (estado), 8);
  c.rotulo_estado = gtk_label_new (NULL);
  c.rotulo_detalhes = gtk_label_new ("");
  gtk_label_set_line_wrap (GTK_LABEL (c.rotulo_estado), TRUE);
  gtk_label_set_xalign (GTK_LABEL (c.rotulo_estado), 0);
  gtk_label_set_xalign (GTK_LABEL (c.rotulo_detalhes), 0);
  gtk_box_pack_start (GTK_BOX (estado), c.rotulo_estado, FALSE, FALSE, 0);
  gtk_box_pack_start (GTK_BOX (estado), c.rotulo_detalhes, FALSE, FALSE, 0);
  moldura = gtk_frame_new ("Estado da recepção");
  gtk_container_add (GTK_CONTAINER (moldura), estado);
  gtk_box_pack_start (GTK_BOX (painel), moldura, FALSE, FALSE, 0);

  /* ---- Área de reprodução (direita) ---- */
  c.area_video = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
  gtk_widget_set_name (c.area_video, "area-video");
  gtk_widget_set_size_request (c.area_video, 640, 360);
  c.aviso_sem_video = gtk_label_new ("Sem vídeo");
  gtk_box_pack_start (GTK_BOX (c.area_video), c.aviso_sem_video, TRUE, TRUE, 0);
  gtk_box_pack_start (GTK_BOX (raiz), c.area_video, TRUE, TRUE, 0);

  css = gtk_css_provider_new ();
  gtk_css_provider_load_from_data (css,
      "#area-video { background-color: #111; color: #aaa; }", -1, NULL);
  gtk_style_context_add_provider_for_screen (gdk_screen_get_default (),
      GTK_STYLE_PROVIDER (css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  g_object_unref (css);

  habilitar_campos (&c, FALSE);
  definir_estado (&c, "#808080", "Parado");

  gtk_widget_show_all (janela);
  gtk_main ();
  return 0;
}
