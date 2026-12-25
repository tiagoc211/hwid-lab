# capture-baseline.ps1 - read-only identifier snapshot for before/after diffs.
# Windows PowerShell 5.1+. Only JSON goes to stdout. Makes no changes.
# Array probes use a leading comma so PowerShell does not unroll empty or
# single-element arrays into null / a bare object when serialized to JSON.
[CmdletBinding()]
param()
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

function Probe {
    param([scriptblock]$Query)
    try {
        $value = & $Query
        if ($null -eq $value) { throw 'Empty result' }
        return [ordered]@{ status = 'observed'; value = $value }
    } catch {
        return [ordered]@{ status = 'unknown'; errorType = $_.Exception.GetType().Name; message = $_.Exception.Message }
    }
}

function Prop {
    param($Object, [string]$Name)
    if ($null -eq $Object) { return $null }
    $p = $Object.PSObject.Properties[$Name]
    if ($null -eq $p) { return $null }
    return $p.Value
}

function GuidText {
    # Storage cmdlets expose Guid as a string in some builds and as an object
    # with a .Guid property in others; normalize both to text (or $null).
    param($Value)
    if ($null -eq $Value) { return $null }
    $inner = Prop $Value 'Guid'
    if ($null -ne $inner) { return [string]$inner }
    return [string]$Value
}

$report = [ordered]@{}
$report.schema = 1
$report.utc = [DateTime]::UtcNow.ToString('o')

$report.os = Probe {
    $os = Get-CimInstance Win32_OperatingSystem
    $cv = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion'
    $cpu = Get-CimInstance Win32_Processor | Select-Object -First 1
    $arch = switch ($cpu.Architecture) { 9 { 'x64' } 12 { 'ARM64' } default { 'other' } }
    [ordered]@{
        caption        = $os.Caption
        build          = $os.BuildNumber
        revision       = (Prop $cv 'UBR')
        displayVersion = (Prop $cv 'DisplayVersion')
        editionId      = (Prop $cv 'EditionID')
        architecture   = $arch
        computerName   = $os.CSName
        installDate    = $os.InstallDate.ToUniversalTime().ToString('o')
        lastBootUTC    = $os.LastBootUpTime.ToUniversalTime().ToString('o')
    }
}

$report.computer = Probe {
    $cs = Get-CimInstance Win32_ComputerSystem
    $csp = Get-CimInstance Win32_ComputerSystemProduct
    $bios = Get-CimInstance Win32_BIOS
    [ordered]@{
        manufacturer      = $cs.Manufacturer
        model             = $cs.Model
        systemFamily      = $cs.SystemFamily
        systemName        = $cs.Name
        systemUuid        = $csp.UUID
        systemProductName = $csp.Name
        systemVendor      = $csp.Vendor
        identifyingNumber = $csp.IdentifyingNumber
        skuNumber         = (Prop $csp 'SKUNumber')
        systemSkuNumber   = $cs.SystemSKUNumber
        biosVendor        = $bios.Manufacturer
        biosVersion       = $bios.SMBIOSBIOSVersion
        biosReleaseDate   = [string]$bios.ReleaseDate
        biosSerial        = $bios.SerialNumber
    }
}

$report.baseboard = Probe {
    $b = Get-CimInstance Win32_BaseBoard
    [ordered]@{ manufacturer = $b.Manufacturer; product = $b.Product; serialNumber = $b.SerialNumber; version = $b.Version }
}

$report.chassis = Probe {
    $e = Get-CimInstance Win32_SystemEnclosure
    [ordered]@{ manufacturer = $e.Manufacturer; serialNumber = $e.SerialNumber; version = $e.Version; smbiosAssetTag = $e.SMBIOSAssetTag }
}

$report.registry = Probe {
    $cv = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion'
    $cvp = Get-ItemProperty $cv
    $mg = (Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Cryptography').MachineGuid
    $hw1 = 'HKLM:\SYSTEM\CurrentControlSet\Control\IDConfigDB\Hardware Profiles\0001'
    $hwp = Get-ItemProperty $hw1 -ErrorAction SilentlyContinue
    $sqm = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\SQMClient' -ErrorAction SilentlyContinue
    [ordered]@{
        machineGuid          = $mg
        productId            = (Prop $cvp 'ProductId')
        editionId            = (Prop $cvp 'EditionID')
        installationType     = (Prop $cvp 'InstallationType')
        hardwareProfileGuid  = (Prop $hwp 'HwProfileGuid')
        hardwareProfileName  = (Prop $hwp 'FriendlyName')
        telemetryMachineId   = (Prop $sqm 'MachineId')
    }
}

$report.volumes = Probe {
    ,@(Get-CimInstance Win32_LogicalDisk | Sort-Object DeviceID | ForEach-Object {
        [ordered]@{
            deviceId     = $_.DeviceID
            volumeName   = $_.VolumeName
            serialNumber = $_.VolumeSerialNumber
            fileSystem   = $_.FileSystem
            size         = [int64]$_.Size
        }
    })
}

$report.volumesDetail = Probe {
    ,@(Get-Volume | Sort-Object DriveLetter | ForEach-Object {
        [ordered]@{
            driveLetter     = [string]$_.DriveLetter
            fileSystemLabel = $_.FileSystemLabel
            fileSystem      = $_.FileSystem
            uniqueId        = [string]$_.UniqueId
            path            = $_.Path
            size            = [int64]$_.Size
        }
    })
}

$report.volumeBootSectors = Probe {
    # Read-only look at the first sector of each fixed NTFS-style volume via the
    # mounted volume device. The 8 bytes at 0x48 are the NTFS volume serial
    # (little-endian); Win32_LogicalDisk exposes the low 32 bits only.
    $out = @()
    foreach ($d in @(Get-CimInstance Win32_LogicalDisk | Where-Object { $_.DriveType -eq 3 -and $_.DeviceID -match '^[A-Z]:$' } | Sort-Object DeviceID)) {
        $entry = [ordered]@{ deviceId = $d.DeviceID }
        try {
            $fs = [System.IO.FileStream]::new('\\.\' + $d.DeviceID, 'Open', 'Read', 'ReadWrite')
            try {
                $buf = New-Object byte[] 512
                $n = $fs.Read($buf, 0, 512)
                if ($n -ne 512) { throw "short read ($n bytes)" }
                $entry.oemId = [System.Text.Encoding]::ASCII.GetString($buf, 3, 8).Trim()
                $entry.serial64 = ('{0:X16}' -f [BitConverter]::ToUInt64($buf, 0x48))
            } finally {
                $fs.Close()
            }
        } catch {
            $entry.error = $_.Exception.Message
        }
        $out += $entry
    }
    ,$out
}

$report.disks = Probe {
    ,@(Get-CimInstance Win32_DiskDrive | Sort-Object Index | ForEach-Object {
        [ordered]@{
            index         = $_.Index
            model         = $_.Model
            serialNumber  = $_.SerialNumber
            firmware      = $_.FirmwareRevision
            interfaceType = $_.InterfaceType
            pnpDeviceId   = $_.PNPDeviceID
            mediaType     = $_.MediaType
            size          = [int64]$_.Size
        }
    })
}

$report.physicalDisks = Probe {
    ,@(Get-PhysicalDisk | Sort-Object DeviceId | ForEach-Object {
        [ordered]@{
            deviceId      = [string]$_.DeviceId
            friendlyName  = $_.FriendlyName
            serialNumber  = $_.SerialNumber
            uniqueId      = [string]$_.UniqueId
            mediaType     = [string]$_.MediaType
            busType       = [string]$_.BusType
            model         = $_.Model
            manufacturer  = $_.Manufacturer
            size          = [int64]$_.Size
        }
    })
}

$report.gpt = Probe {
    $out = @()
    foreach ($d in @(Get-Disk | Sort-Object Number)) {
        $parts = @(Get-Partition -DiskNumber $d.Number | Sort-Object PartitionNumber | ForEach-Object {
            [ordered]@{
                partitionNumber = $_.PartitionNumber
                driveLetter     = [string]$_.DriveLetter
                guid            = (GuidText $_.Guid)
                size            = [int64]$_.Size
                offset          = [int64]$_.Offset
            }
        })
        $out += [ordered]@{
            number       = $d.Number
            guid         = (GuidText $d.Guid)
            serialNumber = $d.SerialNumber
            uniqueId     = [string]$d.UniqueId
            model        = $d.Model
            partitions   = $parts
        }
    }
    ,$out
}

$report.network = Probe {
    $out = @()
    foreach ($a in @(Get-NetAdapter | Sort-Object ifIndex)) {
        $ips = @(Get-NetIPAddress -InterfaceIndex $a.ifIndex -ErrorAction SilentlyContinue | Where-Object { $_.AddressFamily -eq 'IPv4' } | ForEach-Object { $_.IPAddress })
        $out += [ordered]@{
            name          = $a.Name
            description   = $a.InterfaceDescription
            mac           = $a.MacAddress
            status        = [string]$a.Status
            interfaceGuid = [string]$a.InterfaceGuid
            pnpDeviceId   = $a.PnPDeviceID
            ifIndex       = $a.ifIndex
            ipv4          = $ips
        }
    }
    ,$out
}

$report.arp = Probe {
    ,@(Get-NetNeighbor -AddressFamily IPv4 -ErrorAction SilentlyContinue |
        Where-Object { $_.LinkLayerAddress -and $_.LinkLayerAddress -ne '' } |
        Sort-Object InterfaceIndex, IPAddress | ForEach-Object {
            [ordered]@{ ifIndex = $_.InterfaceIndex; ip = $_.IPAddress; mac = $_.LinkLayerAddress; state = [string]$_.State }
        })
}

$report.gpu = Probe {
    ,@(Get-CimInstance Win32_VideoController | ForEach-Object {
        [ordered]@{
            name                = $_.Name
            pnpDeviceId         = $_.PNPDeviceID
            adapterCompatibility = $_.AdapterCompatibility
            driverVersion       = $_.DriverVersion
            driverDate          = [string]$_.DriverDate
            videoProcessor      = $_.VideoProcessor
            deviceId            = $_.DeviceID
        }
    })
}

$report.cpu = Probe {
    ,@(Get-CimInstance Win32_Processor | ForEach-Object {
        [ordered]@{
            name                      = $_.Name
            manufacturer              = $_.Manufacturer
            processorId               = $_.ProcessorId
            architecture              = $_.Architecture
            numberOfCores             = $_.NumberOfCores
            numberOfLogicalProcessors = $_.NumberOfLogicalProcessors
            maxClockSpeed             = $_.MaxClockSpeed
        }
    })
}

$report.memoryModules = Probe {
    ,@(Get-CimInstance Win32_PhysicalMemory | Sort-Object DeviceLocator | ForEach-Object {
        [ordered]@{
            bankLabel        = $_.BankLabel
            deviceLocator    = $_.DeviceLocator
            capacity         = [int64]$_.Capacity
            manufacturer     = $_.Manufacturer
            partNumber       = $_.PartNumber
            serialNumber     = $_.SerialNumber
            speed            = $_.Speed
            smbiosMemoryType = $_.SMBIOSMemoryType
        }
    })
}

$report.tpm = Probe {
    $t = Get-Tpm
    $wt = Get-CimInstance -Namespace 'root\cimv2\security\microsofttpm' -ClassName Win32_Tpm -ErrorAction SilentlyContinue
    [ordered]@{
        tpmPresent         = $t.TpmPresent
        tpmReady           = $t.TpmReady
        tpmEnabled         = $t.TpmEnabled
        tpmActivated       = $t.TpmActivated
        specVersion        = (Prop $wt 'SpecVersion')
        manufacturerIdTxt  = (Prop $wt 'ManufacturerIdTxt')
        manufacturerVersion = (Prop $wt 'ManufacturerVersion')
    }
}

$report.monitors = Probe {
    ,@(Get-CimInstance -Namespace 'root\wmi' -ClassName WmiMonitorID -ErrorAction SilentlyContinue | ForEach-Object {
        $mfg = ''
        if ($_.ManufacturerName) { $mfg = (($_.ManufacturerName | Where-Object { $_ -ne 0 }) | ForEach-Object { [char]$_ }) -join '' }
        $prod = ''
        if ($_.ProductCodeID) { $prod = (($_.ProductCodeID | Where-Object { $_ -ne 0 }) | ForEach-Object { [char]$_ }) -join '' }
        $ser = ''
        if ($_.SerialNumberID) { $ser = (($_.SerialNumberID | Where-Object { $_ -ne 0 }) | ForEach-Object { [char]$_ }) -join '' }
        [ordered]@{
            instanceName      = $_.InstanceName
            manufacturer      = $mfg
            productCode       = $prod
            serialNumber      = $ser
            yearOfManufacture = $_.YearOfManufacture
            weekOfManufacture = $_.WeekOfManufacture
        }
    })
}

$report.usbControllers = Probe {
    ,@(Get-CimInstance Win32_USBController | ForEach-Object {
        [ordered]@{ name = $_.Name; pnpDeviceId = $_.PNPDeviceID; deviceId = $_.DeviceID }
    })
}

$report | ConvertTo-Json -Depth 10
