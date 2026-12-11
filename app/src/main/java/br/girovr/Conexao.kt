package br.girovr

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.net.wifi.WifiManager
import android.os.Handler
import android.os.Looper
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.Response
import okhttp3.WebSocket
import okhttp3.WebSocketListener
import okio.ByteString
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.util.Locale
import java.util.concurrent.TimeUnit

/** Procura o PC com o Giro VR na rede Wi-Fi (resposta por UDP). Devolve "ip:porta" ou null. */
fun procurarPc(ctx: Context, portaDescoberta: Int = 8091): String? {
    val alvos = mutableListOf(InetAddress.getByName("255.255.255.255"))
    try {
        @Suppress("DEPRECATION")
        val dhcp = (ctx.applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager).dhcpInfo
        if (dhcp != null && dhcp.ipAddress != 0 && dhcp.netmask != 0) {
            val b = (dhcp.ipAddress and dhcp.netmask) or dhcp.netmask.inv()
            val bytes = byteArrayOf(b.toByte(), (b shr 8).toByte(), (b shr 16).toByte(), (b shr 24).toByte())
            alvos.add(0, InetAddress.getByAddress(bytes))
        } else if (dhcp != null && dhcp.ipAddress != 0) {
            val ip = dhcp.ipAddress
            val bytes = byteArrayOf(ip.toByte(), (ip shr 8).toByte(), (ip shr 16).toByte(), 255.toByte())
            alvos.add(0, InetAddress.getByAddress(bytes))
        }
    } catch (_: Exception) {}

    return try {
        DatagramSocket().use { s ->
            s.broadcast = true
            s.soTimeout = 800
            val msg = "GIROVR?".toByteArray()
            repeat(4) {
                for (a in alvos) {
                    try { s.send(DatagramPacket(msg, msg.size, a, portaDescoberta)) } catch (_: Exception) {}
                }
                try {
                    val buf = ByteArray(64)
                    val p = DatagramPacket(buf, buf.size)
                    s.receive(p)
                    val txt = String(p.data, 0, p.length).trim()
                    if (txt.startsWith("GIROVR ")) {
                        val porta = txt.removePrefix("GIROVR ").trim().toIntOrNull() ?: 8090
                        return "${p.address.hostAddress}:$porta"
                    }
                } catch (_: Exception) {}
            }
            null
        }
    } catch (_: Exception) {
        null
    }
}

/**
 * Conexão com o servidor do PC.
 * Envia a orientação ("o yaw pitch roll"), pede quadros ("f") e recentraliza ("r").
 * Recebe a tela do PC como JPEG.
 */
class Conexao(
    private val endereco: String,           // "ip:porta"
    private val token: String,
    private val aoMudarEstado: (Boolean) -> Unit,
    private val aoReceberImagem: ((Bitmap) -> Unit)?
) {
    private val cliente = OkHttpClient.Builder()
        .connectTimeout(4, TimeUnit.SECONDS)
        .readTimeout(0, TimeUnit.MILLISECONDS)
        .build()
    private val principal = Handler(Looper.getMainLooper())
    @Volatile private var ws: WebSocket? = null
    @Volatile var conectado = false
        private set
    @Volatile private var ativa = true
    @Volatile var querVideo = false
    @Volatile var pausadoInicial = false
    /** true quando o PC manda a imagem do SteamVR já com os dois olhos lado a lado */
    @Volatile var sbs = false
    @Volatile var ultimoQuadro = 0L
        private set

    // 3 bitmaps reaproveitados para não sobrecarregar a memória
    private val pool = arrayOfNulls<Bitmap>(3)
    private var idxPool = 0

    fun abrir() {
        if (!ativa) return
        val req = Request.Builder().url("ws://$endereco/ws?k=$token").build()
        ws = cliente.newWebSocket(req, object : WebSocketListener() {
            override fun onOpen(webSocket: WebSocket, response: Response) {
                conectado = true
                principal.post { aoMudarEstado(true) }
                if (pausadoInicial) webSocket.send("p1")
                if (querVideo) pedirQuadros()
            }

            override fun onMessage(webSocket: WebSocket, bytes: ByteString) {
                val bmp = decodificar(bytes.toByteArray())
                ultimoQuadro = System.currentTimeMillis()
                if (querVideo) webSocket.send("f")
                if (bmp != null) aoReceberImagem?.invoke(bmp)
            }

            override fun onMessage(webSocket: WebSocket, text: String) {
                if (text.contains("\"tipo\": \"ola\"")) sbs = text.contains("\"sbs\": true")
            }

            override fun onClosing(webSocket: WebSocket, code: Int, reason: String) {
                webSocket.close(1000, null)
            }

            override fun onClosed(webSocket: WebSocket, code: Int, reason: String) = caiu()

            override fun onFailure(webSocket: WebSocket, t: Throwable, response: Response?) = caiu()
        })
    }

    private fun caiu() {
        val estava = conectado
        conectado = false
        if (estava) principal.post { aoMudarEstado(false) }
        if (ativa) principal.postDelayed({ abrir() }, 1000)
    }

    private fun decodificar(dados: ByteArray): Bitmap? {
        val limites = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        BitmapFactory.decodeByteArray(dados, 0, dados.size, limites)
        idxPool = (idxPool + 1) % pool.size
        val reuso = pool[idxPool]
        val op = BitmapFactory.Options().apply {
            inMutable = true
            inPreferredConfig = Bitmap.Config.ARGB_8888
            if (reuso != null && reuso.width == limites.outWidth && reuso.height == limites.outHeight) inBitmap = reuso
        }
        val bmp = try {
            BitmapFactory.decodeByteArray(dados, 0, dados.size, op)
        } catch (_: IllegalArgumentException) {
            BitmapFactory.decodeByteArray(dados, 0, dados.size)
        }
        if (bmp != null) pool[idxPool] = bmp
        return bmp
    }

    fun pedirQuadros() {
        ws?.let { it.send("f"); it.send("f") }
        ultimoQuadro = System.currentTimeMillis()
    }

    fun enviarOrientacao(yaw: Float, pitch: Float, roll: Float) {
        val w = ws ?: return
        if (!conectado || w.queueSize() > 2048) return
        w.send(String.format(Locale.US, "o %.2f %.2f %.2f", yaw, pitch, roll))
    }

    fun pausar(sim: Boolean) {
        pausadoInicial = sim
        ws?.send(if (sim) "p1" else "p0")
    }

    fun recentralizar() {
        ws?.send("r")
    }

    fun fechar() {
        ativa = false
        ws?.close(1000, null)
        principal.removeCallbacksAndMessages(null)
        cliente.dispatcher.executorService.shutdown()
    }
}
