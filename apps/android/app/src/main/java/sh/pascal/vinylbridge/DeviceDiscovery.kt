package sh.pascal.vinylbridge

import android.content.Context
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.os.Build
import android.util.Log

/**
 * Finds the Vinyl Bridge on the LAN via mDNS (_vinylbridge._tcp), the service
 * the ESP32 advertises. Calls [onFound] with a ready-to-use base URL the first
 * time a device resolves.
 */
class DeviceDiscovery(
    context: Context,
    private val onFound: (name: String, baseUrl: String) -> Unit
) {
    private val nsd = context.getSystemService(Context.NSD_SERVICE) as NsdManager
    private var discoveryListener: NsdManager.DiscoveryListener? = null
    private var resolved = false

    fun start() {
        stop()
        resolved = false
        val listener = object : NsdManager.DiscoveryListener {
            override fun onDiscoveryStarted(serviceType: String) {
                Log.d(TAG, "discovery started")
            }

            override fun onServiceFound(info: NsdServiceInfo) {
                Log.d(TAG, "found ${info.serviceName}")
                resolve(info)
            }

            override fun onServiceLost(info: NsdServiceInfo) {}
            override fun onDiscoveryStopped(serviceType: String) {}
            override fun onStartDiscoveryFailed(serviceType: String, errorCode: Int) {
                Log.w(TAG, "start discovery failed: $errorCode")
            }

            override fun onStopDiscoveryFailed(serviceType: String, errorCode: Int) {}
        }
        discoveryListener = listener
        nsd.discoverServices(SERVICE_TYPE, NsdManager.PROTOCOL_DNS_SD, listener)
    }

    fun stop() {
        discoveryListener?.let {
            runCatching { nsd.stopServiceDiscovery(it) }
        }
        discoveryListener = null
    }

    private fun resolve(info: NsdServiceInfo) {
        nsd.resolveService(info, object : NsdManager.ResolveListener {
            override fun onResolveFailed(info: NsdServiceInfo, errorCode: Int) {
                Log.w(TAG, "resolve failed: $errorCode")
            }

            override fun onServiceResolved(info: NsdServiceInfo) {
                if (resolved) return
                val host = hostAddress(info) ?: return
                resolved = true
                val baseUrl = "http://$host:${info.port}"
                Log.d(TAG, "resolved ${info.serviceName} -> $baseUrl")
                onFound(info.serviceName ?: "Vinyl Bridge", baseUrl)
            }
        })
    }

    private fun hostAddress(info: NsdServiceInfo): String? {
        // hostAddresses is the non-deprecated path on API 34+; host on older.
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            info.hostAddresses.firstOrNull()?.let { return it.hostAddress }
        }
        @Suppress("DEPRECATION")
        return info.host?.hostAddress
    }

    companion object {
        private const val TAG = "DeviceDiscovery"
        private const val SERVICE_TYPE = "_vinylbridge._tcp."
    }
}
