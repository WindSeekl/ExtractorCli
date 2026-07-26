param(
    [Parameter(Mandatory = $true)]
    [string]$ExtractorCli
)

$request = @{
    id = 'group-protocol-test'
    type = 'extract-group'
    inputs = @(@{ path = 'missing.osgb' })
    full = @{ simplifyRatio = 1.0; texturePolicy = 'source-original' }
    proxy = @{ output = 'group.proxybin'; targetTriangles = 1; textureScale = 0.5 }
} | ConvertTo-Json -Compress -Depth 4

$response = $request | & $ExtractorCli --worker | ConvertFrom-Json

if ($response.id -ne 'group-protocol-test') {
    throw "Expected the worker to preserve the request id, received '$($response.id)'."
}

if ($response.status -ne 'FAILED' -or $response.message -notmatch 'extract-group requires inputs, full.output, full.b3dm and proxy.output') {
    throw "Expected extract-group validation; received: $($response | ConvertTo-Json -Compress)"
}
