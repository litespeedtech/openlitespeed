<?php

namespace LSWebAdmin\Config\Validation;

use LSWebAdmin\UI\DTbl;

class WorkerVaultPostTableValidationRule implements PostTableValidationRuleInterface
{
    public function Supports($request, $table)
    {
        return $table->Get(DTbl::FLD_ID) === 'S_PROCESS';
    }

    public function Validate($request, $extracted)
    {
        if ($extracted->GetChildVal('workerVault') == '1'
                && trim((string) $extracted->GetChildVal('workerUser')) === '') {
            $extracted->SetChildErr('workerVault', 'Worker Vault requires a Worker User.');
            return -1;
        }

        return 1;
    }
}
