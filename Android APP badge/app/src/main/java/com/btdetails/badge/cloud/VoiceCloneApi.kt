package com.btdetails.badge.cloud

import android.util.Base64
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import kotlinx.serialization.json.putJsonObject
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Request
import okhttp3.RequestBody.Companion.toRequestBody
import java.io.IOException
import java.util.concurrent.TimeUnit
import kotlin.random.Random

/** 本地保存的复刻音色（voice_id 由 DashScope 返回，name 仅本地展示） */
@Serializable
data class ClonedVoice(
    val id: String,
    val name: String,
    val createdAt: Long = 0L,
)

/**
 * 声音复刻接口（DashScope voice-enrollment）。
 *
 * 实测端点：POST /api/v1/services/audio/tts/customization
 * body：{model:"voice-enrollment", input:{action:"create_voice", target_model:"cosyvoice-v3-flash",
 *        prefix:"≤10位字母数字", audio:"data:audio/wav;base64,..."}}
 * 返回 output.voice_id；删除为同端点 action=delete_voice。
 */
object VoiceCloneApi {
    private const val URL =
        "https://dashscope.aliyuncs.com/api/v1/services/audio/tts/customization"
    private val JSON = Json {
        ignoreUnknownKeys = true
        isLenient = true
        encodeDefaults = true
        explicitNulls = false
    }
    private val MEDIA_JSON = "application/json; charset=utf-8".toMediaType()
    private val client = OkHttpClient.Builder()
        .connectTimeout(15, TimeUnit.SECONDS)
        .writeTimeout(60, TimeUnit.SECONDS)
        .readTimeout(60, TimeUnit.SECONDS)
        .callTimeout(90, TimeUnit.SECONDS)
        .build()

    suspend fun createVoice(apiKey: String, wav: ByteArray): Result<String> =
        withContext(Dispatchers.IO) {
            runCatching {
                val prefix = "bdge" + Random.nextInt(100000, 1000000)
                val body = buildJsonObject {
                    put("model", "voice-enrollment")
                    putJsonObject("input") {
                        put("action", "create_voice")
                        // 必须与合成使用的模型一致，否则返回的 voice_id 无法用于 TTS
                        put("target_model", CloudDefaults.TTS_MODEL)
                        put("prefix", prefix)
                        put(
                            "audio",
                            "data:audio/wav;base64," +
                                Base64.encodeToString(wav, Base64.NO_WRAP)
                        )
                    }
                }.toString()
                val req = Request.Builder()
                    .url(URL)
                    .addHeader("Authorization", "Bearer $apiKey")
                    .addHeader("Content-Type", "application/json")
                    .post(body.toRequestBody(MEDIA_JSON))
                    .build()
                client.newCall(req).execute().use { resp ->
                    val raw = runCatching { resp.body?.string() }.getOrNull().orEmpty()
                    if (!resp.isSuccessful) throw IOException(humanError(resp.code, raw))
                    val id = runCatching {
                        JSON.parseToJsonElement(raw).jsonObject["output"]?.jsonObject
                            ?.get("voice_id")?.jsonPrimitive?.content
                    }.getOrNull()
                    if (id.isNullOrBlank()) {
                        throw IOException("服务端未返回 voice_id：${raw.take(160)}")
                    }
                    id
                }
            }
        }

    /** 删除远端音色，失败不影响本地列表清理（尽力而为） */
    suspend fun deleteVoice(apiKey: String, voiceId: String): Result<Unit> =
        withContext(Dispatchers.IO) {
            runCatching {
                val body = buildJsonObject {
                    put("model", "voice-enrollment")
                    putJsonObject("input") {
                        put("action", "delete_voice")
                        put("voice_id", voiceId)
                    }
                }.toString()
                val req = Request.Builder()
                    .url(URL)
                    .addHeader("Authorization", "Bearer $apiKey")
                    .addHeader("Content-Type", "application/json")
                    .post(body.toRequestBody(MEDIA_JSON))
                    .build()
                client.newCall(req).execute().use { resp ->
                    if (!resp.isSuccessful) {
                        val raw = runCatching { resp.body?.string() }.getOrNull().orEmpty()
                        throw IOException(humanError(resp.code, raw))
                    }
                }
            }
        }

    /** 复刻音色被删除/失效时，DashScope 会在 task-failed 里给这类文案 */
    fun isVoiceInvalidError(reason: String): Boolean {
        val s = reason.lowercase()
        if (!s.contains("voice")) return false
        return VOICE_INVALID_HINTS.any { s.contains(it) }
    }

    private val VOICE_INVALID_HINTS = listOf(
        "not found", "not exist", "does not exist", "invalid",
        "unavailable", "not available", "unknown", "deleted",
    )

    private fun humanError(code: Int, raw: String): String {
        val msg = runCatching {
            val o = JSON.parseToJsonElement(raw).jsonObject
            (o["message"] ?: o["Message"] ?: o["code"])?.jsonPrimitive?.content
        }.getOrNull()
        return when (code) {
            401, 403 -> "API Key 无效或无权限（HTTP $code）"
            429 -> "请求过于频繁，请稍后再试（HTTP 429）"
            else -> "HTTP $code" + if (msg.isNullOrBlank()) "" else "：$msg"
        }
    }
}
