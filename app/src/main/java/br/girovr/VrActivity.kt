package br.girovr

import android.app.Activity
import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Rect
import android.graphics.RectF
import android.os.Bundle
import android.os.SystemClock
import android.view.GestureDetector
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.view.WindowManager
import kotlin.math.min

class VrActivity : Activity() {

    private lateinit var prefs: Prefs
    private lateinit var tela: TelaVr
    private var cabeca: Cabeca? = null
    private var conexao: Conexao? = null
    private var pausado = false

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        prefs = Prefs(this)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        if (android.os.Build.VERSION.SDK_INT >= 28) {
            window.attributes = window.attributes.apply {
                layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
            }
        }
        tela = TelaVr(this, prefs) { recentralizar() }
        setContentView(tela)
        esconderBarras()
    }

    @Suppress("DEPRECATION")
    private fun esconderBarras() {
        window.decorView.systemUiVisibility = (View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                or View.SYSTEM_UI_FLAG_FULLSCREEN
                or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                or View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                or View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                or View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN)
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) esconderBarras()
    }

    override fun onResume() {
        super.onResume()
        val endereco = intent.getStringExtra("endereco") ?: prefs.endereco
        val c = Conexao(endereco, prefs.token,
            aoMudarEstado = { ok -> tela.conectado = ok; tela.postInvalidate() },
            aoReceberImagem = { bmp -> tela.novaImagem(bmp) })
        c.querVideo = true
        c.pausadoInicial = pausado
        conexao = c
        tela.conexao = c
        c.abrir()
        cabeca = Cabeca(this) { y, p, r -> c.enviarOrientacao(y, p, r) }.also { it.iniciar() }
        tela.iniciarVigia()
    }

    override fun onPause() {
        super.onPause()
        tela.pararVigia()
        cabeca?.parar(); cabeca = null
        conexao?.fechar(); conexao = null
        tela.conexao = null
    }

    private fun recentralizar() {
        conexao?.recentralizar()
        tela.aviso("Centralizado")
    }

    private fun alternarPausa() {
        pausado = !pausado
        conexao?.pausar(pausado)
        tela.pausado = pausado
        tela.aviso(if (pausado) "Cabeça pausada" else "Cabeça ativa")
    }

    // Volume + recentraliza, volume - pausa/retoma a cabeça (dá para apertar com o celular no óculos)
    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        val k = event.keyCode
        if (k == KeyEvent.KEYCODE_VOLUME_UP || k == KeyEvent.KEYCODE_VOLUME_DOWN) {
            if (event.action == KeyEvent.ACTION_DOWN && event.repeatCount == 0) {
                if (k == KeyEvent.KEYCODE_VOLUME_UP) recentralizar() else alternarPausa()
            }
            return true
        }
        return super.dispatchKeyEvent(event)
    }
}

/** Desenha a tela do PC: duas imagens (VR box) ou uma (tela única). */
class TelaVr(ctx: Context, private val prefs: Prefs, private val aoRecentralizar: () -> Unit) : View(ctx) {

    @Volatile private var imagem: Bitmap? = null
    @Volatile var conectado = false
    var pausado = false
    var conexao: Conexao? = null

    private var quadros = 0
    private var tFps = SystemClock.uptimeMillis()
    private var fps = 0f
    private var avisoTxt = ""
    private var avisoAte = 0L

    private val pintaImg = Paint(Paint.FILTER_BITMAP_FLAG)
    private val pintaTxt = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.WHITE; textAlign = Paint.Align.CENTER }
    private val pintaDivisor = Paint().apply { color = Color.rgb(17, 17, 17) }
    private val destino = RectF()
    private val fonteEsq = Rect()
    private val fonteDir = Rect()

    private val gestos = GestureDetector(ctx, object : GestureDetector.SimpleOnGestureListener() {
        override fun onDown(e: MotionEvent) = true
        override fun onDoubleTap(e: MotionEvent): Boolean { aoRecentralizar(); return true }
    })

    init { setBackgroundColor(Color.BLACK) }

    override fun onTouchEvent(event: MotionEvent): Boolean = gestos.onTouchEvent(event)

    fun novaImagem(bmp: Bitmap) {
        imagem = bmp
        quadros++
        postInvalidate()
    }

    fun aviso(t: String) {
        avisoTxt = t
        avisoAte = SystemClock.uptimeMillis() + 1200
        invalidate()
        postDelayed({ invalidate() }, 1300)
    }

    // destrava o vídeo se algum pedido se perder, e atualiza o FPS
    private val vigia = object : Runnable {
        override fun run() {
            val c = conexao
            if (c != null && c.conectado && System.currentTimeMillis() - c.ultimoQuadro > 3000) c.pedirQuadros()
            val agora = SystemClock.uptimeMillis()
            fps = quadros * 1000f / (agora - tFps).coerceAtLeast(1)
            quadros = 0; tFps = agora
            if (prefs.mostrarFps || !conectado) invalidate()
            postDelayed(this, 1000)
        }
    }
    fun iniciarVigia() { removeCallbacks(vigia); postDelayed(vigia, 1000) }
    fun pararVigia() = removeCallbacks(vigia)

    override fun onDraw(canvas: Canvas) {
        val w = width.toFloat(); val h = height.toFloat()
        canvas.drawColor(Color.BLACK)
        val e = prefs.escala / 100f
        val img = imagem
        if (conexao?.sbs == true && img != null && !prefs.modoVr) {
            // "Tela única" no modo SteamVR: mostra a imagem crua do PC, inteira, sem dividir
            olho(canvas, w / 2f, h / 2f, w * e, h * e, 0f, w)
        } else if (conexao?.sbs == true && img != null) {
            // imagem do SteamVR: um olho em cada metade. Cada metade vai para o centro
            // da sua lente, com o tamanho e a distância ajustáveis no app.
            val meia = w / 2f
            val sep = prefs.separacao / 200f * meia
            fonteEsq.set(0, 0, img.width / 2, img.height)
            fonteDir.set(img.width / 2, 0, img.width, img.height)
            if (prefs.olho960) {
                // cada olho num quadro fixo de 960x540 pixels, centrado na sua metade
                val lw = min(960f * e, meia); val lh = min(540f * e, h)
                quadroFixo(canvas, meia / 2f - sep, h / 2f, lw, lh, 0f, meia, fonteEsq)
                quadroFixo(canvas, meia + meia / 2f + sep, h / 2f, lw, lh, meia, meia, fonteDir)
            } else {
                olho(canvas, meia / 2f - sep, h / 2f, meia * e, h * e, 0f, meia, fonteEsq)
                olho(canvas, meia + meia / 2f + sep, h / 2f, meia * e, h * e, meia, meia, fonteDir)
            }
            canvas.drawRect(meia - 1f, 0f, meia + 1f, h, pintaDivisor)
        } else if (prefs.modoVr) {
            val meia = w / 2f
            val sep = prefs.separacao / 200f * meia
            olho(canvas, meia / 2f - sep, h / 2f, meia * e, h * e, 0f, meia)
            olho(canvas, meia + meia / 2f + sep, h / 2f, meia * e, h * e, meia, meia)
            canvas.drawRect(meia - 1f, 0f, meia + 1f, h, pintaDivisor)
        } else {
            olho(canvas, w / 2f, h / 2f, w * e, h * e, 0f, w)
        }
    }

    /** Desenha a parte "fonte" da imagem esticada exatamente num quadro lw x lh. */
    private fun quadroFixo(c: Canvas, cx: Float, cy: Float, lw: Float, lh: Float, rx: Float, rw: Float, fonte: Rect) {
        val img = imagem ?: return
        if (img.isRecycled) return
        c.save()
        c.clipRect(rx, 0f, rx + rw, height.toFloat())
        destino.set(cx - lw / 2f, cy - lh / 2f, cx + lw / 2f, cy + lh / 2f)
        c.drawBitmap(img, fonte, destino, pintaImg)
        c.restore()
        olho(c, cx, cy, 0f, 0f, rx, rw, fonte, soTexto = true)
    }

    private fun olho(c: Canvas, cx: Float, cy: Float, maxW: Float, maxH: Float, rx: Float, rw: Float,
                     fonte: Rect? = null, soTexto: Boolean = false) {
        c.save()
        c.clipRect(rx, 0f, rx + rw, height.toFloat())
        val img = imagem
        if (!soTexto && img != null && !img.isRecycled) {
            val fw = (fonte?.width() ?: img.width).toFloat()
            val fh = (fonte?.height() ?: img.height).toFloat()
            val s = min(maxW / fw, maxH / fh)
            val iw = fw * s; val ih = fh * s
            destino.set(cx - iw / 2f, cy - ih / 2f, cx + iw / 2f, cy + ih / 2f)
            c.drawBitmap(img, fonte, destino, pintaImg)
        }
        pintaTxt.textSize = height * 0.04f
        pintaTxt.color = Color.WHITE
        if (!conectado) c.drawText("Conectando ao PC…", cx, cy, pintaTxt)
        else if (img == null) c.drawText("Aguardando a tela do PC…", cx, cy, pintaTxt)
        if (prefs.mostrarFps) {
            pintaTxt.color = Color.argb(190, 255, 255, 255)
            c.drawText("${fps.toInt()} fps", cx, height * 0.12f, pintaTxt)
        }
        if (pausado) {
            pintaTxt.color = Color.argb(200, 242, 163, 58)
            c.drawText("⏸", rx + rw * 0.12f, height * 0.12f, pintaTxt)
        }
        if (SystemClock.uptimeMillis() < avisoAte) {
            pintaTxt.color = Color.rgb(242, 163, 58)
            c.drawText(avisoTxt, cx, height * 0.2f, pintaTxt)
        }
        c.restore()
    }
}
