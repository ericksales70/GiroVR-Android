package br.girovr

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.os.Bundle
import android.text.Editable
import android.text.InputType
import android.text.TextWatcher
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.SeekBar
import android.widget.TextView
import kotlin.concurrent.thread
import kotlin.math.roundToInt

/** Configurações guardadas no celular. */
class Prefs(ctx: Context) {
    private val sp = ctx.getSharedPreferences("girovr", Context.MODE_PRIVATE)
    var endereco: String
        get() = sp.getString("endereco", "") ?: ""
        set(v) = sp.edit().putString("endereco", v).apply()
    var token: String
        get() = sp.getString("token", "") ?: ""
        set(v) = sp.edit().putString("token", v).apply()
    var modoVr: Boolean
        get() = sp.getBoolean("modoVr", true)
        set(v) = sp.edit().putBoolean("modoVr", v).apply()
    var escala: Int
        get() = sp.getInt("escala", 92)
        set(v) = sp.edit().putInt("escala", v).apply()
    var separacao: Int   // -30..30 (meios por cento)
        get() = sp.getInt("separacao", 0)
        set(v) = sp.edit().putInt("separacao", v).apply()
    var mostrarFps: Boolean
        get() = sp.getBoolean("fps", false)
        set(v) = sp.edit().putBoolean("fps", v).apply()
    /** SteamVR + VR box: cada olho desenhado num quadro fixo de 960x540 pixels */
    var olho960: Boolean
        get() = sp.getBoolean("olho960", true)
        set(v) = sp.edit().putBoolean("olho960", v).apply()
}

class MainActivity : Activity() {

    private lateinit var prefs: Prefs
    private lateinit var txtEstado: TextView
    private lateinit var ponto: View
    private lateinit var txtAngulos: TextView
    private lateinit var campoIp: EditText
    private lateinit var campoCodigo: EditText
    private lateinit var btnModoVr: Button
    private lateinit var btnModoTela: Button
    private var cabeca: Cabeca? = null
    private var conexao: Conexao? = null
    private var procurando = false

    private val corFundo = Color.rgb(13, 15, 18)
    private val corCard = Color.rgb(22, 25, 30)
    private val corTexto = Color.rgb(232, 232, 232)
    private val corCinza = Color.rgb(138, 145, 156)
    private val corLaranja = Color.rgb(242, 163, 58)

    private fun dp(v: Int) = (v * resources.displayMetrics.density).roundToInt()

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        prefs = Prefs(this)
        window.statusBarColor = corFundo
        window.navigationBarColor = corFundo

        val col = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(20), dp(24), dp(20), dp(32))
        }
        val scroll = ScrollView(this).apply { setBackgroundColor(corFundo); addView(col) }
        setContentView(scroll)

        col.addView(texto("Giro VR", 26f, corTexto, negrito = true))
        col.addView(texto("O celular vira o óculos: o giroscópio move a câmera e a tela do PC aparece aqui.", 14f, corCinza).apply {
            setPadding(0, dp(2), 0, dp(16))
        })

        // --- conexão ---
        val cardCon = card()
        val linhaEstado = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL; gravity = Gravity.CENTER_VERTICAL }
        ponto = View(this).apply {
            background = GradientDrawable().apply { shape = GradientDrawable.OVAL; setColor(Color.rgb(192, 57, 43)) }
            layoutParams = LinearLayout.LayoutParams(dp(10), dp(10)).apply { rightMargin = dp(10) }
        }
        txtEstado = texto("Desconectado", 15f, corTexto)
        linhaEstado.addView(ponto); linhaEstado.addView(txtEstado)
        cardCon.addView(linhaEstado)

        cardCon.addView(rotulo("Código de acesso (aparece na janela do PC)"))
        campoCodigo = campo(prefs.token, "ex.: a1b2c3", InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS)
        cardCon.addView(campoCodigo)

        cardCon.addView(rotulo("Endereço do PC"))
        campoIp = campo(prefs.endereco, "automático (ou ex.: 192.168.0.10)", InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_URI)
        cardCon.addView(campoIp)

        val btnProcurar = botao("Procurar PC na rede", false) { procurar() }
        cardCon.addView(btnProcurar, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply { topMargin = dp(12) })
        col.addView(cardCon)

        campoCodigo.addTextChangedListener(observador { prefs.token = it.trim(); reconectar() })
        campoIp.addTextChangedListener(observador { prefs.endereco = it.trim(); reconectar() })

        // --- sensor ---
        val cardSensor = card()
        cardSensor.addView(rotulo("Teste do sensor"))
        txtAngulos = texto("yaw 0°   pitch 0°   roll 0°", 17f, corTexto).apply { typeface = Typeface.MONOSPACE }
        cardSensor.addView(txtAngulos)
        cardSensor.addView(texto("Gire o celular deitado (paisagem): virar à direita aumenta o yaw, olhar para cima aumenta o pitch.", 12.5f, corCinza).apply {
            setPadding(0, dp(8), 0, 0)
        })
        col.addView(cardSensor)

        // --- exibição ---
        val cardTela = card()
        cardTela.addView(rotulo("Modo de exibição"))
        val linhaModo = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        btnModoVr = botao("VR box (2 imagens)", false) { prefs.modoVr = true; pintarModo() }
        btnModoTela = botao("Tela única", false) { prefs.modoVr = false; pintarModo() }
        linhaModo.addView(btnModoVr, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply { rightMargin = dp(6) })
        linhaModo.addView(btnModoTela, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        cardTela.addView(linhaModo)
        pintarModo()

        val rotEscala = rotulo("")
        cardTela.addView(rotEscala)
        cardTela.addView(barra(40, 100, prefs.escala) { v -> prefs.escala = v; rotEscala.text = "Tamanho da imagem: $v%" })
        rotEscala.text = "Tamanho da imagem: ${prefs.escala}%"

        val rotSep = rotulo("")
        cardTela.addView(rotSep)
        cardTela.addView(barra(0, 60, prefs.separacao + 30) { v ->
            prefs.separacao = v - 30
            rotSep.text = "Distância entre os olhos: ${fmtSep(prefs.separacao)}"
        })
        rotSep.text = "Distância entre os olhos: ${fmtSep(prefs.separacao)}"

        val chkFps = CheckBox(this).apply {
            text = "Mostrar FPS do vídeo"; setTextColor(corTexto); isChecked = prefs.mostrarFps
            buttonTintList = android.content.res.ColorStateList.valueOf(corLaranja)
            setOnCheckedChangeListener { _, c -> prefs.mostrarFps = c }
        }
        cardTela.addView(chkFps)
        val chk960 = CheckBox(this).apply {
            text = "SteamVR: cada olho em 960×540 pixels"; setTextColor(corTexto); isChecked = prefs.olho960
            buttonTintList = android.content.res.ColorStateList.valueOf(corLaranja)
            setOnCheckedChangeListener { _, c -> prefs.olho960 = c }
        }
        cardTela.addView(chk960)
        col.addView(cardTela)

        // --- começar ---
        val btnComecar = botao("Começar", true) { comecar() }
        col.addView(btnComecar, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(56)).apply { topMargin = dp(6) })

        col.addView(texto(
            "• Volume +: recentraliza (ou dois toques na tela, ou View + Menu no controle por 1 s).\n" +
            "• Volume −: pausa/retoma a cabeça (útil para pilotar a nave).\n" +
            "• Sair: botão voltar.\n" +
            "• Com o PC no modo SteamVR: \"VR box\" põe cada olho na sua lente; \"Tela única\" mostra a imagem do PC inteira, como chega.\n" +
            "• No PC, deixe o jogo em janela sem bordas (tela cheia exclusiva pode ficar preta).",
            13f, corCinza).apply { setPadding(0, dp(14), 0, 0); setLineSpacing(0f, 1.25f) })
    }

    private fun fmtSep(v: Int): String = (if (v > 0) "+" else "") + String.format(java.util.Locale.US, "%.1f", v / 2f)

    override fun onResume() {
        super.onResume()
        cabeca = Cabeca(this) { y, p, r ->
            txtAngulos.text = String.format(java.util.Locale.US, "yaw %4d°  pitch %4d°  roll %4d°", y.roundToInt(), p.roundToInt(), r.roundToInt())
        }.also { if (!it.iniciar()) txtAngulos.text = "Este celular não tem giroscópio" }
        if (prefs.endereco.isBlank()) procurar() else reconectar()
    }

    override fun onPause() {
        super.onPause()
        cabeca?.parar(); cabeca = null
        conexao?.fechar(); conexao = null
    }

    private fun enderecoCompleto(): String {
        val e = prefs.endereco
        return if (e.contains(":")) e else "$e:8090"
    }

    private fun reconectar() {
        conexao?.fechar(); conexao = null
        mostrarEstado(false)
        if (prefs.endereco.isBlank() || prefs.token.isBlank()) {
            txtEstado.text = if (prefs.token.isBlank()) "Digite o código de acesso" else "Procure o PC ou digite o endereço"
            return
        }
        txtEstado.text = "Conectando em ${prefs.endereco}…"
        conexao = Conexao(enderecoCompleto(), prefs.token, { ok -> mostrarEstado(ok) }, null).also { it.abrir() }
    }

    private fun mostrarEstado(ok: Boolean) {
        (ponto.background as GradientDrawable).setColor(if (ok) Color.rgb(46, 204, 113) else Color.rgb(192, 57, 43))
        if (ok) txtEstado.text = "Conectado ao PC"
        else if (conexao != null) txtEstado.text = "Conectando em ${prefs.endereco}…"
    }

    private fun procurar() {
        if (procurando) return
        procurando = true
        txtEstado.text = "Procurando o PC na rede…"
        thread {
            val achado = procurarPc(this)
            runOnUiThread {
                procurando = false
                if (achado != null) {
                    campoIp.setText(achado.substringBefore(":8090"))
                } else {
                    txtEstado.text = "PC não encontrado. Ele está ligado com o Giro VR aberto e no mesmo Wi-Fi?"
                }
            }
        }
    }

    private fun comecar() {
        if (prefs.token.isBlank()) { txtEstado.text = "Digite o código de acesso"; return }
        if (prefs.endereco.isBlank()) { procurar(); return }
        startActivity(Intent(this, VrActivity::class.java).putExtra("endereco", enderecoCompleto()))
    }

    // ---------- pequenos ajudantes de interface ----------
    private fun texto(t: String, tam: Float, cor: Int, negrito: Boolean = false) = TextView(this).apply {
        text = t; textSize = tam; setTextColor(cor)
        if (negrito) typeface = Typeface.DEFAULT_BOLD
    }

    private fun rotulo(t: String) = texto(t, 14f, Color.rgb(201, 206, 214)).apply { setPadding(0, dp(14), 0, dp(6)) }

    private fun card() = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(dp(16), dp(10), dp(16), dp(16))
        background = GradientDrawable().apply { cornerRadius = dp(12).toFloat(); setColor(corCard) }
        layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply { bottomMargin = dp(12) }
    }

    private fun campo(valor: String, dica: String, tipo: Int) = EditText(this).apply {
        setText(valor); hint = dica; inputType = tipo; setSingleLine()
        setTextColor(corTexto); setHintTextColor(Color.rgb(90, 96, 106))
        setPadding(dp(12), dp(10), dp(12), dp(10))
        background = GradientDrawable().apply { cornerRadius = dp(8).toFloat(); setColor(Color.rgb(15, 17, 21)); setStroke(dp(1), Color.rgb(43, 49, 59)) }
    }

    private fun botao(t: String, destaque: Boolean, acao: () -> Unit) = Button(this).apply {
        text = t; isAllCaps = false; textSize = if (destaque) 17f else 14f
        setTextColor(if (destaque) Color.rgb(17, 17, 17) else corTexto)
        background = GradientDrawable().apply {
            cornerRadius = dp(if (destaque) 12 else 8).toFloat()
            setColor(if (destaque) corLaranja else Color.rgb(15, 17, 21))
            if (!destaque) setStroke(dp(1), Color.rgb(43, 49, 59))
        }
        if (destaque) typeface = Typeface.DEFAULT_BOLD
        setOnClickListener { acao() }
    }

    private fun pintarModo() {
        for ((b, ativo) in listOf(btnModoVr to prefs.modoVr, btnModoTela to !prefs.modoVr)) {
            (b.background as GradientDrawable).setColor(if (ativo) corTexto else Color.rgb(15, 17, 21))
            b.setTextColor(if (ativo) corFundo else corTexto)
        }
    }

    private fun barra(min: Int, max: Int, valor: Int, mudou: (Int) -> Unit) = SeekBar(this).apply {
        this.max = max - min
        progress = (valor - min).coerceIn(0, max - min)
        progressTintList = android.content.res.ColorStateList.valueOf(corTexto)
        thumbTintList = android.content.res.ColorStateList.valueOf(corTexto)
        setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(s: SeekBar?, p: Int, user: Boolean) = mudou(p + min)
            override fun onStartTrackingTouch(s: SeekBar?) {}
            override fun onStopTrackingTouch(s: SeekBar?) {}
        })
    }

    private fun observador(depois: (String) -> Unit) = object : TextWatcher {
        override fun beforeTextChanged(s: CharSequence?, a: Int, b: Int, c: Int) {}
        override fun onTextChanged(s: CharSequence?, a: Int, b: Int, c: Int) {}
        override fun afterTextChanged(s: Editable?) = depois(s?.toString() ?: "")
    }
}
