package br.girovr

import android.content.Context
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import android.view.Surface
import android.view.WindowManager
import kotlin.math.asin
import kotlin.math.atan2
import kotlin.math.hypot

/**
 * Lê o giroscópio (GAME_ROTATION_VECTOR: sem bússola, não dá "pulos")
 * e devolve yaw / pitch / roll em graus, já compensando a rotação da tela.
 */
class Cabeca(private val ctx: Context, private val aoLer: (Float, Float, Float) -> Unit) : SensorEventListener {

    private val sm = ctx.getSystemService(Context.SENSOR_SERVICE) as SensorManager
    private val sensor: Sensor? =
        sm.getDefaultSensor(Sensor.TYPE_GAME_ROTATION_VECTOR) ?: sm.getDefaultSensor(Sensor.TYPE_ROTATION_VECTOR)
    private val r = FloatArray(9)
    private var ultimoRoll = 0f

    val nomeSensor: String
        get() = when (sensor?.type) {
            Sensor.TYPE_GAME_ROTATION_VECTOR -> "giroscópio"
            Sensor.TYPE_ROTATION_VECTOR -> "giroscópio + bússola"
            else -> "sem sensor"
        }

    fun iniciar(): Boolean {
        val s = sensor ?: return false
        sm.registerListener(this, s, 10_000) // ~100 leituras por segundo
        return true
    }

    fun parar() = sm.unregisterListener(this)

    @Suppress("DEPRECATION")
    private fun anguloTela(): Int {
        val wm = ctx.getSystemService(Context.WINDOW_SERVICE) as WindowManager
        return when (wm.defaultDisplay.rotation) {
            Surface.ROTATION_90 -> 90
            Surface.ROTATION_180 -> 180
            Surface.ROTATION_270 -> 270
            else -> 0
        }
    }

    override fun onSensorChanged(e: SensorEvent) {
        SensorManager.getRotationMatrixFromVector(r, e.values)
        val a = calcular(r, anguloTela())
        aoLer(a[0], a[1], a[2])
    }

    override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) {}

    /** r: matriz 3x3 (linhas) que leva vetores do celular para o mundo (Z para cima). */
    fun calcular(r: FloatArray, anguloTela: Int): FloatArray {
        // "cima" da imagem nos eixos do celular
        val cima = when (anguloTela) {
            90 -> floatArrayOf(1f, 0f, 0f)
            180 -> floatArrayOf(0f, -1f, 0f)
            270 -> floatArrayOf(-1f, 0f, 0f)
            else -> floatArrayOf(0f, 1f, 0f)
        }
        // para onde a pessoa olha = para dentro da tela (-Z do celular)
        val f0 = -r[2]; val f1 = -r[5]; val f2 = -r[8]
        val u0 = r[0] * cima[0] + r[1] * cima[1] + r[2] * cima[2]
        val u1 = r[3] * cima[0] + r[4] * cima[1] + r[5] * cima[2]
        val u2 = r[6] * cima[0] + r[7] * cima[1] + r[8] * cima[2]

        val grau = (180.0 / Math.PI).toFloat()
        val yaw = atan2(f0, f1) * grau
        val pitch = asin(f2.coerceIn(-1f, 1f)) * grau
        var hx = f1; var hy = -f0              // direita horizontal = f x Z
        val n = hypot(hx, hy)
        var roll = ultimoRoll
        if (n > 1e-3f) {
            hx /= n; hy /= n
            val n0 = hy * f2; val n1 = -hx * f2; val n2 = hx * f1 - hy * f0   // cima nivelado = h x f
            val dh = u0 * hx + u1 * hy
            val d0 = u0 * n0 + u1 * n1 + u2 * n2
            roll = atan2(dh, d0) * grau
            ultimoRoll = roll
        }
        return floatArrayOf(yaw, pitch, roll)
    }
}
