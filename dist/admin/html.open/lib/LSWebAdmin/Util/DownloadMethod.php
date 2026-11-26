<?php

namespace LSWebAdmin\Util;

/** Select the same external download tools used by Build PHP. */
class DownloadMethod
{
    public static function detect($path, $os = null)
    {
        if ($os === null) {
            $os = php_uname('s');
        }
        if (strpos($os, 'FreeBSD') !== false && self::available('fetch', $path)) {
            return 'fetch';
        }
        if (self::available('curl', $path)) {
            return 'curl';
        }
        if (self::available('wget', $path)) {
            return 'wget';
        }
        return false;
    }

    private static function available($command, $path)
    {
        $output = [];
        $status = 1;
        exec('PATH=' . escapeshellarg($path) . ' command -v ' . escapeshellarg($command) . ' >/dev/null 2>&1', $output, $status);
        return $status === 0;
    }
}
