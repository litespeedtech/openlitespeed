<?php

namespace LSWebAdmin\Util;

class ReleaseDownloader
{
    const TOOL_PATH = '/usr/bin:/bin:/usr/local/bin';

    public function download($httpsUrl, $destination)
    {
        if (strpos($httpsUrl, 'https://download.litespeedtech.com/') !== 0) {
            return false;
        }
        $temp = $this->createTempFile($destination);
        if ($temp === false) {
            return false;
        }

        $method = $this->detectMethod();
        $ok = $method !== false && $this->downloadHttps($method, $httpsUrl, $temp);
        if (!$ok) {
            $ok = $this->downloadPhpHttps($httpsUrl, $temp);
        }
        if (!$ok) {
            // Compatibility fallback: this transfer is not protected from
            // network tampering. Record the downgrade for operators.
            error_log('[WebAdmin Console] HTTPS release download failed or unavailable; trying HTTP fallback.');
            $ok = $this->downloadHttp('http://' . substr($httpsUrl, 8), $temp);
        }
        clearstatcache(true, $temp);
        if ($ok && @filesize($temp) > 0) {
            $ok = @rename($temp, $destination);
        } else {
            $ok = false;
        }
        if (!$ok) {
            @unlink($temp);
        }
        return $ok;
    }

    /**
     * Exclusively create a sibling temp file so the final rename stays on one
     * filesystem. Built from the destination path rather than tempnam(), which
     * resolves symlinks and would misreport a symlinked SERVER_ROOT.
     */
    protected function createTempFile($destination)
    {
        $prefix = dirname($destination) . '/.' . basename($destination) . '.';
        for ($i = 0; $i < 5; $i++) {
            $temp = $prefix . str_replace('.', '', uniqid('', true)) . '.part';
            $fp = @fopen($temp, 'x');
            if ($fp !== false) {
                fclose($fp);
                return $temp;
            }
        }
        return false;
    }

    protected function detectMethod()
    {
        return DownloadMethod::detect(self::TOOL_PATH);
    }

    protected function downloadHttps($method, $url, $destination)
    {
        $options = [
            'curl' => 'curl -q --fail --silent --show-error --location --proto =https --proto-redir =https --connect-timeout 15 --max-time 600 -o ',
            'wget' => 'wget -nv --max-redirect=0 --connect-timeout=15 --read-timeout=60 --tries=2 -O ',
            'fetch' => 'fetch -A -T 60 -o ',
        ];
        if (!isset($options[$method])) {
            return false;
        }
        $output = [];
        $status = 1;
        $cmd = 'PATH=' . escapeshellarg(self::TOOL_PATH) . ' ' . $options[$method]
            . escapeshellarg($destination) . ' ' . escapeshellarg($url) . ' 2>&1';
        exec($cmd, $output, $status);
        return $status === 0;
    }

    protected function downloadPhpHttps($url, $destination)
    {
        if (!in_array('https', stream_get_wrappers(), true)) {
            return false;
        }
        return $this->downloadStream($url, $destination, [
            'http' => ['follow_location' => 0, 'timeout' => 60],
            'ssl' => ['verify_peer' => true, 'verify_peer_name' => true],
        ]);
    }

    protected function downloadHttp($url, $destination)
    {
        // Stream to disk: the shipped admin PHP has a 128M memory_limit.
        return $this->downloadStream($url, $destination, [
            'http' => ['follow_location' => 0, 'timeout' => 60],
        ]);
    }

    private function downloadStream($url, $destination, $options)
    {
        $in = @fopen($url, 'rb', false, stream_context_create($options));
        if ($in === false) {
            return false;
        }
        $meta = stream_get_meta_data($in);
        $headers = isset($meta['wrapper_data']) ? (array) $meta['wrapper_data'] : [];
        $ok = $this->copyResponse($in, $destination, $headers);
        fclose($in);
        return $ok;
    }

    protected function copyResponse($in, $destination, $headers)
    {
        $expected = $this->responseLength($headers);
        if ($expected === false) {
            return false;
        }
        $out = @fopen($destination, 'wb');
        if ($out === false) {
            return false;
        }
        $copied = @stream_copy_to_stream($in, $out);
        $meta = stream_get_meta_data($in);
        $closed = @fclose($out);
        return $closed && $copied === $expected && empty($meta['timed_out']);
    }

    private function responseLength($headers)
    {
        if (!isset($headers[0]) || !preg_match('#^HTTP/\S+\s+200\b#', $headers[0])) {
            return false;
        }
        $length = null;
        foreach ($headers as $header) {
            if (preg_match('/^transfer-encoding\s*:/i', $header)) {
                return false;
            }
            if (preg_match('/^content-length\s*:\s*(\d+)\s*$/i', $header, $matches)) {
                $number = ltrim($matches[1], '0');
                if ($number === '' || strlen($number) > strlen((string) PHP_INT_MAX)
                    || (strlen($number) === strlen((string) PHP_INT_MAX) && strcmp($number, (string) PHP_INT_MAX) > 0)) {
                    return false;
                }
                $value = (int) $number;
                if ($length !== null && $length !== $value) {
                    return false;
                }
                $length = $value;
            } elseif (preg_match('/^content-length\s*:/i', $header)) {
                return false;
            }
        }
        return $length === null ? false : $length;
    }
}
