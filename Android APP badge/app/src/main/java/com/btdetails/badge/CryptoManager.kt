package com.btdetails.badge

import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import android.util.Base64
import android.util.Log
import java.security.KeyStore
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

/**
 * DashScope API Key 加密器 (AndroidKeyStore AES-256-GCM)。
 *
 * 设计要点:
 *  - 密钥硬件级保存在 AndroidKeyStore, 不可导出; 卸载重装后密钥销毁, 旧密文作废。
 *  - 密文格式: "enc1:" + Base64(IV[12B] + GCM密文+Tag)。前缀用于区分旧版明文(迁移判定)。
 *  - 加密/解密失败一律返回 null, 由调用方决定回退策略, 绝不抛出到 UI 层。
 *  - minSdk 28 完整支持 AES-GCM KeyGenParameterSpec。
 */
object CryptoManager {
    private const val TAG = "CryptoManager"
    private const val KEY_ALIAS = "badge_dashscope_api_key"
    private const val ANDROID_KEYSTORE = "AndroidKeyStore"
    private const val TRANSFORM = "AES/GCM/NoPadding"
    private const val IV_LEN = 12
    private const val TAG_BITS = 128

    /** 密文前缀: DataStore 中以该前缀区分"Keystore 加密密文"与旧版明文 */
    const val PREFIX = "enc1:"

    /** 取已存在的 Keystore 密钥, 不存在则生成 AES-256 GCM 密钥 */
    private fun getOrCreateKey(): SecretKey {
        val ks = KeyStore.getInstance(ANDROID_KEYSTORE).apply { load(null) }
        (ks.getKey(KEY_ALIAS, null) as? SecretKey)?.let { return it }
        val gen = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, ANDROID_KEYSTORE)
        gen.init(
            KeyGenParameterSpec.Builder(
                KEY_ALIAS,
                KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT
            )
                .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
                .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
                .setKeySize(256)
                .build()
        )
        return gen.generateKey()
    }

    /** 加密; 任意异常(Keystore 不可用等)返回 null, 调用方不应落盘明文 */
    fun encrypt(plain: String): String? = runCatching {
        val cipher = Cipher.getInstance(TRANSFORM)
        cipher.init(Cipher.ENCRYPT_MODE, getOrCreateKey())
        val blob = cipher.iv + cipher.doFinal(plain.toByteArray(Charsets.UTF_8))
        PREFIX + Base64.encodeToString(blob, Base64.NO_WRAP)
    }.onFailure { Log.e(TAG, "加密失败", it) }.getOrNull()

    /**
     * 解密 Keystore 密文。
     * @return 明文; 非本格式/密钥丢失(如跨设备恢复)/损坏时返回 null
     */
    fun decrypt(stored: String): String? {
        if (!stored.startsWith(PREFIX)) return null
        return runCatching {
            val blob = Base64.decode(stored.removePrefix(PREFIX), Base64.NO_WRAP)
            if (blob.size <= IV_LEN) return null
            val cipher = Cipher.getInstance(TRANSFORM)
            cipher.init(
                Cipher.DECRYPT_MODE, getOrCreateKey(),
                GCMParameterSpec(TAG_BITS, blob, 0, IV_LEN)
            )
            String(cipher.doFinal(blob, IV_LEN, blob.size - IV_LEN), Charsets.UTF_8)
        }.onFailure { Log.w(TAG, "解密失败(密钥丢失或数据损坏?)", it) }.getOrNull()
    }
}
